/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* research-module.c - research mode: search, read the pages, a cited answer */

#include <libresearch.h>
#include <ai-glib.h>
#include <string.h>

#include "ai-setup.h"
#include "research-module.h"
#include "research-render.h"
#include "research-run.h"

/*
 * The "research" module (built with `make AI=1`, opt-in:
 * modules.research.enabled) is a private answer engine: a question is
 * searched, the best pages are read, and the model writes an answer that
 * cites every statement as [n]. See research-run.c for one run.
 *
 * It brings:
 *   - the LQL source command `research "question", pages: N, deep: TRUE`
 *     (an LqlSourceProvider), whose table the CLI (`libresearch
 *     research`), /api/v1/research, /query and saved-query feeds present
 *   - /x/research/{start,poll,export}, the fragments of the /research page
 *   - a link on results pages: research this question
 *   - the action-less signal "run-started", so the CLI can show progress
 *
 * Web runs live in memory for ttl seconds and are capped in number. Runs
 * are limited per client per minute (web) and in total (max_busy, every
 * surface). The provider resolves like the ai module's (apps.ai-tui unless
 * modules.research.provider / model say otherwise) and gets the same file
 * policy. Confidential searches are never researched.
 */

#define SECTION "modules.research"

/* ------------------------------------------------------------------------ */
/* Settings (modules.research)                                              */
/* ------------------------------------------------------------------------ */

typedef struct
{
	gchar     *provider;
	gchar     *model;
	gchar     *app;
	gchar     *ai_config;
	gboolean   allow_files;
	gboolean   allow_public;
	gboolean   local_only;        /* refuse providers that leave this network */
	gchar     *workdir;
	gchar     *system_prompt;
	gint64     pages;            /* pages read by default */
	gint64     max_pages;        /* the most a query may ask for */
	gint64     page_chars;
	gdouble    min_relevance;
	gint64     max_per_domain;
	gint64     concurrency;
	gboolean   deep;             /* deep by default */
	gint64     deep_queries;
	gint64     max_tokens;
	gint64     timeout;
	gint64     cache_max_age;    /* -1: never use the personal index */
	gboolean   archive_fallback; /* dead pages from the Wayback Machine */
	gint64     per_minute;
	gint64     max_busy;
	gint64     ttl;
	gint64     max_runs;
	gint64     max_turns;        /* follow-up questions per web run */
} Settings;

static void
settings_clear(
	Settings  *s
){
	g_free(s->provider);
	g_free(s->model);
	g_free(s->app);
	g_free(s->ai_config);
	g_free(s->workdir);
	g_free(s->system_prompt);
	memset(s, 0, sizeof *s);
}

static void
settings_defaults(
	Settings  *s
){
	settings_clear(s);
	s->provider = g_strdup("");
	s->model = g_strdup("");
	s->app = g_strdup("ai-tui");
	s->ai_config = g_strdup("");
	s->workdir = g_strdup("");
	s->system_prompt = g_strdup("");
	s->pages = 6;
	s->max_pages = 12;
	s->page_chars = 12000;
	s->min_relevance = 0.7;
	s->max_per_domain = 2;
	s->concurrency = 4;
	s->deep = FALSE;
	s->deep_queries = 3;
	s->max_tokens = 3000;
	s->timeout = 240;
	s->cache_max_age = 604800;
	s->archive_fallback = TRUE;
	s->per_minute = 3;
	s->max_busy = 2;
	s->ttl = 3600;
	s->max_runs = 50;
	s->max_turns = 20;
}

/* ------------------------------------------------------------------------ */
/* The module                                                               */
/* ------------------------------------------------------------------------ */

typedef struct
{
	gchar           *id;
	LrsResearchRun  *run;
	GCancellable    *cancellable;
	gint64           used;
} WebRun;

struct _LrsResearchModule
{
	LrsModule     parent_instance;
	Settings      settings;
	LrsAiSetup    setup;
	LrsContext   *context;      /* borrowed while active */
	gchar        *model_label;  /* "ollama · model" */
	GHashTable   *runs;         /* id -> WebRun */
	GHashTable   *rates;        /* client -> RateWindow */
	guint         busy;
	guint         sweep_id;
	LqlSource    *source;       /* the "research" command */
};

enum
{
	SIGNAL_RUN_STARTED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void web_extension_init(LrsWebExtensionInterface *iface);
static void source_provider_init(LqlSourceProviderInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LrsResearchModule, lrs_research_module, LRS_TYPE_MODULE,
	G_IMPLEMENT_INTERFACE(LRS_TYPE_WEB_EXTENSION, web_extension_init)
	G_IMPLEMENT_INTERFACE(LQL_TYPE_SOURCE_PROVIDER, source_provider_init))

static void
web_run_free(
	gpointer  data
){
	WebRun *web = data;

	g_cancellable_cancel(web->cancellable);
	g_object_unref(web->cancellable);
	g_object_unref(web->run);
	g_free(web->id);
	g_free(web);
}

/* Every minute: forget web runs unused for longer than ttl. */
static gboolean
sweep(
	gpointer  user_data
){
	LrsResearchModule *self = user_data;
	gint64 now = g_get_monotonic_time();
	GHashTableIter iter;
	gpointer value;

	g_hash_table_iter_init(&iter, self->runs);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		if (now - ((WebRun *)value)->used > self->settings.ttl * G_USEC_PER_SEC)
			g_hash_table_iter_remove(&iter);
	return G_SOURCE_CONTINUE;
}

/* Forgets the least recently used web run (the store is full). */
static void
evict_oldest(
	LrsResearchModule  *self
){
	GHashTableIter iter;
	gpointer value;
	WebRun *oldest = NULL;

	g_hash_table_iter_init(&iter, self->runs);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		if (oldest == NULL || ((WebRun *)value)->used < oldest->used)
			oldest = value;
	if (oldest != NULL)
		g_hash_table_remove(self->runs, oldest->id);
}

typedef struct
{
	gint64  window;
	gint64  count;
} RateWindow;

/* Web runs per client per minute. */
static gboolean
rate_allow(
	LrsResearchModule  *self,
	const gchar        *client
){
	gint64 minute = g_get_monotonic_time() / (60 * G_USEC_PER_SEC);
	RateWindow *window = g_hash_table_lookup(self->rates, client != NULL ? client : "");

	if (window == NULL) {
		window = g_new0(RateWindow, 1);
		g_hash_table_insert(self->rates, g_strdup(client != NULL ? client : ""), window);
	}
	if (window->window != minute) {
		window->window = minute;
		window->count = 0;
	}
	if (window->count >= self->settings.per_minute)
		return FALSE;
	window->count++;
	return TRUE;
}

/* The options of one run: the settings, with what a request may change
 * (pages up to max_pages, deep). */
static LrsResearchOptions
run_options(
	LrsResearchModule  *self,
	gint64              pages,
	gboolean            deep
){
	Settings *s = &self->settings;
	LrsResearchOptions options = { 0 };

	options.pages = (guint)CLAMP(pages > 0 ? pages : s->pages, 1, MIN(s->max_pages, LRS_RESEARCH_MAX_PAGES));
	options.page_chars = (glong)s->page_chars;
	options.min_relevance = s->min_relevance;
	options.max_per_domain = (guint)s->max_per_domain;
	options.concurrency = (guint)s->concurrency;
	options.deep = deep;
	options.deep_queries = (guint)s->deep_queries;
	options.max_tokens = (gint)s->max_tokens;
	options.timeout = (guint)s->timeout;
	options.cache_max_age = s->cache_max_age;
	options.archive_fallback = s->archive_fallback;
	options.system_prompt = s->system_prompt[0] != '\0' ? s->system_prompt : NULL;
	return options;
}

static void
on_run_over(
	GObject       *object,
	GAsyncResult  *result,
	gpointer       user_data
);

/*
 * A new run, counted against max_busy until it is over; started. @callback
 * gets the run when it is over (NULL for web runs, which are polled).
 */
static LrsResearchRun *
start_run(
	LrsResearchModule    *self,
	const gchar          *question,
	LrsQuery             *base,
	LrsLens              *lens,
	gint64                pages,
	gboolean              deep,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data,
	GError              **error
){
	g_autoptr(GObject) provider = NULL;
	LrsResearchOptions options = run_options(self, pages, deep);
	LrsResearchRun *run;
	GTask *task;

	if (self->context == NULL) {
		g_set_error_literal(error, LRS_ERROR, LRS_ERROR_MODULE, "the research module is not active");
		return NULL;
	}
	if ((gint64)self->busy >= self->settings.max_busy) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_BLOCKED,
		            "research is busy with %u other run%s; try again shortly", self->busy,
		            self->busy == 1 ? "" : "s");
		return NULL;
	}
	provider = lrs_ai_setup_new_provider(&self->setup, error);
	if (provider == NULL)
		return NULL;

	run = lrs_research_run_new(self->context, provider, question, base, lens, &options);
	self->busy++;
	g_signal_emit(self, signals[SIGNAL_RUN_STARTED], 0, run);
	/* the task carries the caller's callback; on_run_over ends the count */
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_task_data(task, g_object_ref(run), g_object_unref);
	lrs_research_run_start(run, cancellable, on_run_over, task);
	return run;
}

static void
on_run_over(
	GObject       *object,
	GAsyncResult  *result,
	gpointer       user_data
){
	g_autoptr(GTask) task = user_data;
	LrsResearchModule *self = g_task_get_source_object(task);
	GError *error = NULL;

	self->busy--;
	if (lrs_research_run_finish(LRS_RESEARCH_RUN(object), result, &error))
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_error(task, error);
}

/* ------------------------------------------------------------------------ */
/* The LQL command: research "question", pages: N, deep: TRUE               */
/* ------------------------------------------------------------------------ */

#define RESEARCH_TYPE_SOURCE (research_source_get_type())
G_DECLARE_FINAL_TYPE(ResearchSource, research_source, RESEARCH, SOURCE, GObject)

struct _ResearchSource
{
	GObject             parent_instance;
	LrsResearchModule  *module;   /* borrowed: the module owns the source */
};

static void research_source_iface_init(LqlSourceInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(ResearchSource, research_source, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(LQL_TYPE_SOURCE, research_source_iface_init))

static void
research_source_class_init(ResearchSourceClass *klass)
{
	(void)klass;
}

static void
research_source_init(ResearchSource *self)
{
	(void)self;
}

static const gchar *
source_get_name(
	LqlSource  *source
){
	(void)source;
	return LRS_LQL_RESEARCH_COMMAND;
}

static GPtrArray *
source_get_columns(
	LqlSource  *source
){
	(void)source;
	return lrs_research_columns();
}

static GPtrArray *
source_get_parameters(
	LqlSource  *source
){
	GPtrArray *params = g_ptr_array_new_with_free_func((GDestroyNotify)lql_column_unref);

	(void)source;
	g_ptr_array_add(params, lql_column_new("pages", LQL_VALUE_TYPE_INT,
	                                       "pages read (up to modules.research.max_pages)"));
	g_ptr_array_add(params, lql_column_new("deep", LQL_VALUE_TYPE_BOOLEAN,
	                                       "also run follow-up searches the model writes"));
	g_ptr_array_add(params, lql_column_new("engines", LQL_VALUE_TYPE_ARRAY,
	                                       "only these engines' results, as for search"));
	return params;
}

/*
 * The searches' base: the run's (the request's parameters and the
 * visitor's preferences), with the engines parameter when given: an
 * Array of Strings or one comma-separated String, as for search.
 */
static LrsQuery *
request_base(
	LqlFetchRequest  *request,
	LqlExecutor      *executor,
	GError          **error
){
	LrsQuery *run_base = lrs_lql_executor_get_base(executor);
	LqlValue *engines = lql_fetch_request_get_param(request, "engines");
	g_autoptr(LrsQuery) base = run_base != NULL ? lrs_query_copy(run_base) : lrs_query_new("");
	g_autoptr(GStrvBuilder) builder = g_strv_builder_new();
	g_auto(GStrv) ids = NULL;

	if (engines == NULL || lql_value_is_null(engines))
		return g_steal_pointer(&base);
	if (lql_value_get_value_type(engines) == LQL_VALUE_TYPE_STRING) {
		g_auto(GStrv) parts = g_strsplit(lql_value_get_string(engines), ",", -1);
		guint i;

		for (i = 0; parts[i] != NULL; i++)
			if (g_strstrip(parts[i])[0] != '\0')
				g_strv_builder_add(builder, parts[i]);
	} else if (lql_value_get_value_type(engines) == LQL_VALUE_TYPE_ARRAY) {
		GPtrArray *items = lql_value_get_array(engines);
		guint i;

		for (i = 0; i < items->len; i++) {
			LqlValue *item = g_ptr_array_index(items, i);

			if (lql_value_get_value_type(item) != LQL_VALUE_TYPE_STRING) {
				g_set_error_literal(error, LQL_ERROR, LQL_ERROR_EVALUATION,
				                    "research: engines must be Strings");
				return NULL;
			}
			g_strv_builder_add(builder, lql_value_get_string(item));
		}
	} else {
		g_set_error_literal(error, LQL_ERROR, LQL_ERROR_EVALUATION,
		                    "research: engines must be an Array of Strings or a String");
		return NULL;
	}
	ids = g_strv_builder_end(builder);
	lrs_query_set_engines(base, (const gchar * const *)ids);
	return g_steal_pointer(&base);
}

/* deep: the parameter, or the module's default. */
static gboolean
request_deep(
	ResearchSource   *self,
	LqlFetchRequest  *request
){
	LqlValue *deep = lql_fetch_request_get_param(request, "deep");

	if (deep != NULL && lql_value_get_value_type(deep) == LQL_VALUE_TYPE_BOOLEAN)
		return lql_value_get_boolean(deep);
	return self->module->settings.deep;
}

/* A run may take the model's timeout per answer (planning and writing in
 * a deep run) plus two minutes of searching and reading. */
static gint64
source_get_extra_time_ms(
	LqlSource        *source,
	LqlFetchRequest  *request
){
	ResearchSource *self = RESEARCH_SOURCE(source);
	gint64 answers = request != NULL && request_deep(self, request) ? 2 : 1;

	return (self->module->settings.timeout * answers + 120) * 1000;
}

static void
on_lql_run_done(
	GObject       *object,
	GAsyncResult  *result,
	gpointer       user_data
){
	g_autoptr(GTask) task = user_data;
	LrsResearchModule *self = LRS_RESEARCH_MODULE(object);
	LrsResearchRun *run = g_task_get_task_data(G_TASK(result));
	GError *error = NULL;

	if (!g_task_propagate_boolean(G_TASK(result), &error)) {
		g_task_return_new_error(task, LQL_ERROR, LQL_ERROR_SOURCE, "research: %s", error->message);
		g_error_free(error);
		return;
	}
	g_task_return_pointer(task, lrs_research_run_to_table(run, self->model_label),
	                      (GDestroyNotify)lql_table_unref);
}

static void
source_fetch_async(
	LqlSource            *source,
	LqlFetchRequest      *request,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	ResearchSource *self = RESEARCH_SOURCE(source);
	GTask *task = g_task_new(source, cancellable, callback, user_data);
	LqlExecutor *executor = lql_fetch_request_get_executor(request);
	LqlValue *pages = lql_fetch_request_get_param(request, "pages");
	g_autoptr(GError) error = NULL;
	g_autoptr(LrsResearchRun) run = NULL;
	g_autoptr(LrsQuery) base = NULL;
	gint64 n = 0;

	g_task_set_source_tag(task, source_fetch_async);
	if (lql_fetch_request_get_n_args(request) != 1 ||
	    lql_value_get_value_type(lql_fetch_request_get_arg(request, 0)) != LQL_VALUE_TYPE_STRING) {
		g_task_return_new_error(task, LQL_ERROR, LQL_ERROR_EVALUATION,
		                        "research takes one string, the question: research \"why ...\"");
		g_object_unref(task);
		return;
	}
	if (pages != NULL) {
		if (lql_value_get_value_type(pages) != LQL_VALUE_TYPE_INT || lql_value_get_int(pages) < 1) {
			g_task_return_new_error(task, LQL_ERROR, LQL_ERROR_EVALUATION, "research: pages must be a positive Int");
			g_object_unref(task);
			return;
		}
		n = lql_value_get_int(pages);
	}
	/* rows that were confidential earlier in this run never reach a model */
	if (lrs_lql_executor_is_confidential(executor)) {
		g_task_return_new_error(task, LQL_ERROR, LQL_ERROR_SOURCE,
		                        "research: the query searched a confidential engine; nothing is sent to the "
		                        "AI provider");
		g_object_unref(task);
		return;
	}
	base = request_base(request, executor, &error);
	if (base == NULL) {
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}
	run = start_run(self->module, lql_value_get_string(lql_fetch_request_get_arg(request, 0)),
	                base, lrs_lql_executor_get_lens(executor), n,
	                request_deep(self, request), cancellable, on_lql_run_done, task, &error);
	if (run == NULL) {
		g_task_return_new_error(task, LQL_ERROR, LQL_ERROR_SOURCE, "research: %s", error->message);
		g_object_unref(task);
	}
}

static LqlTable *
source_fetch_finish(
	LqlSource     *source,
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, source), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

static gchar *
source_explain(
	LqlSource        *source,
	LqlFetchRequest  *request
){
	ResearchSource *self = RESEARCH_SOURCE(source);

	return g_strdup_printf("research: search, read up to %" G_GINT64_FORMAT " pages, then %s writes a cited "
	                       "answer%s", self->module->settings.max_pages,
	                       self->module->model_label != NULL ? self->module->model_label : "the model",
	                       request_deep(self, request) ? " (deep: follow-up searches first)" : "");
}

static void
research_source_iface_init(LqlSourceInterface *iface)
{
	iface->get_name = source_get_name;
	iface->get_columns = source_get_columns;
	iface->get_parameters = source_get_parameters;
	iface->get_extra_time_ms = source_get_extra_time_ms;
	iface->explain = source_explain;
	iface->fetch_async = source_fetch_async;
	iface->fetch_finish = source_fetch_finish;
}

/* LqlSourceProvider: the "research" command while the module is active. */
static GPtrArray *
get_source_commands(
	LqlSourceProvider  *provider
){
	LrsResearchModule *self = LRS_RESEARCH_MODULE(provider);
	GPtrArray *out = g_ptr_array_new_with_free_func(g_object_unref);

	if (self->context != NULL && self->source != NULL)
		g_ptr_array_add(out, g_object_ref(self->source));
	return out;
}

static void
source_provider_init(LqlSourceProviderInterface *iface)
{
	iface->get_source_commands = get_source_commands;
}

/* ------------------------------------------------------------------------ */
/* LrsWebExtension: /x/research                                             */
/* ------------------------------------------------------------------------ */

static const gchar *
get_mount(
	LrsWebExtension  *ext
){
	(void)ext;
	return "research";
}

/* On a results page: research this question on the /research page. */
static gchar *
render_panel(
	LrsWebExtension    *ext,
	LrsSearchResponse  *response,
	LrsWebRequest      *page
){
	LrsResearchModule *self = LRS_RESEARCH_MODULE(ext);
	g_autofree gchar *encoded = NULL;
	LrsModule *ai;

	(void)page;
	if (self->context == NULL || response->results->len == 0 || response->redirect != NULL ||
	    response->query->confidential || response->query->text == NULL)
		return NULL;
	/* with the ai module active its panel carries this link */
	ai = lrs_module_manager_find(lrs_context_get_modules(self->context), "ai");
	if (ai != NULL && lrs_module_is_active(ai))
		return NULL;
	encoded = g_uri_escape_string(response->query->text, NULL, FALSE);
	return g_strdup_printf("<section class=\"research-panel\" aria-label=\"Research\">"
	                       "<a href=\"/research?q=%s\">Research this: read the pages, get a cited answer</a>"
	                       "</section>", encoded);
}

static gchar *
get_css(
	LrsWebExtension  *ext
){
	(void)ext;
	return g_strdup(lrs_research_css());
}

static LrsWebReply *
reply_note(
	guint         status,
	const gchar  *text
){
	g_autofree gchar *escaped = lrs_text_escape_html(text);
	g_autofree gchar *html = g_strdup_printf("<div class=\"notice error\">%s</div>", escaped);

	return lrs_web_reply_new(status, NULL, html);
}

/* A fresh 128-bit random id, hex. */
static gchar *
random_id(void)
{
	return g_strdup_printf("%08x%08x%08x%08x", g_random_int(), g_random_int(), g_random_int(), g_random_int());
}

static gboolean
param_true(
	LrsWebRequest  *request,
	const gchar    *name
){
	const gchar *v = lrs_web_request_get_param(request, name);

	return g_strcmp0(v, "1") == 0 || g_strcmp0(v, "on") == 0 || g_strcmp0(v, "true") == 0;
}

/* A follow-up answer is over: it no longer counts against max_busy. */
static void
on_follow_up_over(
	GObject       *object,
	GAsyncResult  *result,
	gpointer       user_data
){
	LrsResearchModule *self = user_data;
	g_autoptr(GError) error = NULL;

	self->busy--;
	if (!lrs_research_run_ask_finish(LRS_RESEARCH_RUN(object), result, &error))
		g_debug("research: follow-up: %s", error->message);
}

static LrsWebReply *
dispatch(
	LrsResearchModule  *self,
	LrsWebRequest      *request
){
	gboolean post = g_strcmp0(request->method, "POST") == 0;
	const gchar *id = lrs_web_request_get_param(request, "r");
	WebRun *web = id != NULL ? g_hash_table_lookup(self->runs, id) : NULL;

	if (self->context == NULL)
		return reply_note(503, "Research is not active.");

	/* start: a new run from the question */
	if (g_strcmp0(request->action, "start") == 0) {
		const gchar *q = lrs_web_request_get_param(request, "q");
		g_autofree gchar *question = q != NULL ? g_strstrip(g_strdup(q)) : NULL;
		g_autoptr(GError) error = NULL;
		g_autoptr(LrsQuery) base = NULL;
		g_autofree gchar *body = NULL;
		const gchar *category = lrs_web_request_get_param(request, "category");
		LrsCategory cat;
		LrsResearchRun *run;

		if (!post)
			return reply_note(405, "Use POST.");
		if (question == NULL || question[0] == '\0' || strlen(question) > LRS_RESEARCH_MAX_QUESTION)
			return reply_note(400, "Ask a question of up to 2000 characters.");
		if (!rate_allow(self, request->client))
			return reply_note(429, "Too many research runs from this address; try again in a minute.");
		base = lrs_query_new(question);
		if (category != NULL && lrs_category_from_string(category, &cat))
			base->category = cat;
		/* engines=a,b: only those engines, as on /search */
		if (lrs_web_request_get_param(request, "engines") != NULL) {
			g_auto(GStrv) ids = g_strsplit(lrs_web_request_get_param(request, "engines"), ",", -1);

			lrs_query_set_engines(base, (const gchar * const *)ids);
		}
		web = g_new0(WebRun, 1);
		web->cancellable = g_cancellable_new();
		run = start_run(self, question, base, lrs_context_get_lens(self->context), 0,
		                param_true(request, "deep"), web->cancellable, NULL, NULL, &error);
		if (run == NULL) {
			g_object_unref(web->cancellable);
			g_free(web);
			return reply_note(error->domain == LRS_ERROR && error->code == LRS_ERROR_BLOCKED ? 503 : 500,
			                  error->message);
		}
		if ((gint64)g_hash_table_size(self->runs) >= self->settings.max_runs)
			evict_oldest(self);
		web->id = random_id();
		web->run = run;
		web->used = g_get_monotonic_time();
		g_hash_table_insert(self->runs, web->id, web);
		body = lrs_research_render_body(run, web->id, request->mount_url, self->model_label,
		                                                  (guint)self->settings.max_turns);
		return lrs_web_reply_new_html(body);
	}

	if (web == NULL)
		return reply_note(404, "This research run has expired; ask again.");
	web->used = g_get_monotonic_time();

	/* poll: the run's fragment, which polls itself while it works */
	if (g_strcmp0(request->action, "poll") == 0) {
		g_autofree gchar *body = lrs_research_render_body(web->run, web->id, request->mount_url, self->model_label,
		                                                  (guint)self->settings.max_turns);

		return lrs_web_reply_new_html(body);
	}

	/* ask: a follow-up question about the finished answer */
	if (g_strcmp0(request->action, "ask") == 0) {
		const gchar *message = lrs_web_request_get_param(request, "message");
		g_autofree gchar *body = NULL;

		if (!post)
			return reply_note(405, "Use POST.");
		if (lrs_research_run_get_phase(web->run) != LRS_RESEARCH_PHASE_DONE ||
		    lrs_research_run_is_answering(web->run))
			return reply_note(409, "Wait for the current answer first.");
		if (message == NULL || message[strspn(message, " \t\r\n")] == '\0' ||
		    strlen(message) > LRS_RESEARCH_MAX_FOLLOW_UP)
			return reply_note(400, "Ask a question of up to 2000 characters.");
		if ((gint64)lrs_research_run_get_follow_ups(web->run)->len >= self->settings.max_turns)
			return reply_note(429, "This answer has reached its follow-up limit.");
		if (!rate_allow(self, request->client))
			return reply_note(429, "Too many questions from this address; try again in a minute.");
		if ((gint64)self->busy >= self->settings.max_busy)
			return reply_note(503, "Research is busy with other answers; try again shortly.");
		self->busy++;
		lrs_research_run_ask_async(web->run, message, web->cancellable, on_follow_up_over, self);
		body = lrs_research_render_body(web->run, web->id, request->mount_url, self->model_label,
		                                (guint)self->settings.max_turns);
		return lrs_web_reply_new_html(body);
	}

	/* export: the finished answer as org, Markdown, JSON, YAML or text */
	if (g_strcmp0(request->action, "export") == 0) {
		g_autoptr(LqlTable) table = NULL;
		g_autoptr(GError) error = NULL;
		g_autofree gchar *text = NULL;
		LrsResearchFormat format = LRS_RESEARCH_FORMAT_ORG;

		if (lrs_research_run_get_phase(web->run) != LRS_RESEARCH_PHASE_DONE)
			return reply_note(409, "The answer is not finished yet.");
		if (lrs_web_request_get_param(request, "format") != NULL &&
		    !lrs_research_format_from_string(lrs_web_request_get_param(request, "format"), &format))
			return reply_note(400, "format must be org, markdown, json, yaml or text.");
		table = lrs_research_run_to_table(web->run, self->model_label);
		text = lrs_lql_research_format(table, format, &error);
		if (text == NULL)
			return reply_note(500, error->message);
		return lrs_web_reply_new(200, lrs_research_format_content_type(format), text);
	}
	return reply_note(404, "Unknown action.");
}

static void
handle_async(
	LrsWebExtension      *ext,
	LrsWebRequest        *request,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	g_autoptr(GTask) task = g_task_new(ext, cancellable, callback, user_data);

	/* every action answers at once; a run works on behind it */
	g_task_return_pointer(task, dispatch(LRS_RESEARCH_MODULE(ext), request), (GDestroyNotify)lrs_web_reply_unref);
}

static LrsWebReply *
handle_finish(
	LrsWebExtension  *ext,
	GAsyncResult     *result,
	GError          **error
){
	(void)ext;
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
web_extension_init(LrsWebExtensionInterface *iface)
{
	iface->get_mount = get_mount;
	iface->render_panel = render_panel;
	iface->get_css = get_css;
	iface->handle_async = handle_async;
	iface->handle_finish = handle_finish;
}

/* ------------------------------------------------------------------------ */
/* LrsModule                                                                */
/* ------------------------------------------------------------------------ */

#define read_int(c, k, lo, hi, o, e) lrs_ai_config_read_int((c), SECTION, (k), (lo), (hi), (o), (e))
#define read_bool(c, k, o, e) lrs_ai_config_read_bool((c), SECTION, (k), (o), (e))

static gboolean
lrs_research_module_configure(
	LrsModule    *module,
	YamlMapping  *config,
	GError      **error
){
	LrsResearchModule *self = LRS_RESEARCH_MODULE(module);
	static const gchar * const known[] = {
		"enabled", "provider", "model", "app", "ai_config", "allow_files", "allow_public", "local_only", "workdir",
		"system_prompt", "pages", "max_pages", "page_chars", "min_relevance", "max_per_domain", "concurrency",
		"deep", "deep_queries", "max_tokens", "timeout", "cache_max_age", "archive_fallback", "per_minute", "max_busy", "ttl",
		"max_runs", "max_turns", NULL
	};
	Settings s = { 0 };

	settings_defaults(&s);
	if (config != NULL) {
		lrs_ai_config_read_string(config, "provider", &s.provider);
		lrs_ai_config_read_string(config, "model", &s.model);
		lrs_ai_config_read_string(config, "app", &s.app);
		lrs_ai_config_read_string(config, "ai_config", &s.ai_config);
		lrs_ai_config_read_string(config, "workdir", &s.workdir);
		lrs_ai_config_read_string(config, "system_prompt", &s.system_prompt);
		if (!lrs_ai_config_check_keys(config, SECTION, known, error) ||
		    !read_bool(config, "allow_files", &s.allow_files, error) ||
		    !read_bool(config, "allow_public", &s.allow_public, error) ||
		    !read_bool(config, "local_only", &s.local_only, error) ||
		    !read_int(config, "pages", 1, LRS_RESEARCH_MAX_PAGES, &s.pages, error) ||
		    !read_int(config, "max_pages", 1, LRS_RESEARCH_MAX_PAGES, &s.max_pages, error) ||
		    !read_int(config, "page_chars", 500, 50000, &s.page_chars, error) ||
		    !lrs_ai_config_read_probability(config, SECTION, "min_relevance", &s.min_relevance, error) ||
		    !read_int(config, "max_per_domain", 0, LRS_RESEARCH_MAX_PAGES, &s.max_per_domain, error) ||
		    !read_int(config, "concurrency", 1, 16, &s.concurrency, error) ||
		    !read_bool(config, "deep", &s.deep, error) ||
		    !read_bool(config, "archive_fallback", &s.archive_fallback, error) ||
		    !read_int(config, "deep_queries", 1, 6, &s.deep_queries, error) ||
		    !read_int(config, "max_tokens", 64, 32000, &s.max_tokens, error) ||
		    !read_int(config, "timeout", 5, 1800, &s.timeout, error) ||
		    !read_int(config, "cache_max_age", -1, G_GINT64_CONSTANT(315360000), &s.cache_max_age, error) ||
		    !read_int(config, "per_minute", 1, 1000, &s.per_minute, error) ||
		    !read_int(config, "max_busy", 1, 100, &s.max_busy, error) ||
		    !read_int(config, "ttl", 60, 86400, &s.ttl, error) ||
		    !read_int(config, "max_runs", 1, 10000, &s.max_runs, error) ||
		    !read_int(config, "max_turns", 0, 200, &s.max_turns, error)) {
			settings_clear(&s);
			return FALSE;
		}
		if (s.pages > s.max_pages) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "%s.pages (%" G_GINT64_FORMAT ") is above max_pages "
			            "(%" G_GINT64_FORMAT ")", SECTION, s.pages, s.max_pages);
			settings_clear(&s);
			return FALSE;
		}
	}
	settings_clear(&self->settings);
	self->settings = s;
	return TRUE;
}

static gboolean
lrs_research_module_activate(
	LrsModule   *module,
	LrsContext  *context,
	GError     **error
){
	LrsResearchModule *self = LRS_RESEARCH_MODULE(module);
	Settings *s = &self->settings;
	ResearchSource *source;

	/* research costs money and sends pages to a third party: a public
	 * instance must say it wants that */
	if (lrs_config_get_bool(lrs_context_get_config(context), "server.public") && !s->allow_public) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_FORBIDDEN,
		            "the research module does not run on a server.public instance unless "
		            "modules.research.allow_public is true");
		return FALSE;
	}
	if (!lrs_ai_setup_init(&self->setup, SECTION, s->ai_config, s->app, s->provider, s->model, s->allow_files,
	                       s->workdir, error))
		return FALSE;

	/* local_only: nothing the model is sent may leave this network */
	if (s->local_only) {
		g_autofree gchar *reason = NULL;

		if (!lrs_ai_setup_is_local(&self->setup, &reason)) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_FORBIDDEN, "%s.local_only: refusing %s: %s", SECTION,
			            ai_provider_type_to_string(self->setup.provider_type), reason);
			lrs_ai_setup_clear(&self->setup);
			return FALSE;
		}
	}
	g_free(self->model_label);
	self->model_label = lrs_ai_setup_describe(&self->setup);

	source = g_object_new(RESEARCH_TYPE_SOURCE, NULL);
	source->module = self;
	g_clear_object(&self->source);
	self->source = LQL_SOURCE(source);

	self->context = context;
	self->sweep_id = g_timeout_add_seconds(60, sweep, self);
	g_message("research: using %s, %" G_GINT64_FORMAT " pages per run%s", self->model_label, s->pages,
	          s->allow_files ? " (local file access allowed)" : "");
	return TRUE;
}

static void
lrs_research_module_deactivate(
	LrsModule  *module
){
	LrsResearchModule *self = LRS_RESEARCH_MODULE(module);

	if (self->sweep_id != 0) {
		g_source_remove(self->sweep_id);
		self->sweep_id = 0;
	}
	g_hash_table_remove_all(self->runs);
	self->context = NULL;
}

static void
lrs_research_module_finalize(GObject *object)
{
	LrsResearchModule *self = LRS_RESEARCH_MODULE(object);

	if (self->sweep_id != 0)
		g_source_remove(self->sweep_id);
	g_hash_table_unref(self->runs);
	g_hash_table_unref(self->rates);
	g_clear_object(&self->source);
	g_free(self->model_label);
	lrs_ai_setup_clear(&self->setup);
	settings_clear(&self->settings);
	G_OBJECT_CLASS(lrs_research_module_parent_class)->finalize(object);
}

static void
lrs_research_module_class_init(LrsResearchModuleClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = lrs_research_module_finalize;
	LRS_MODULE_CLASS(klass)->configure = lrs_research_module_configure;
	LRS_MODULE_CLASS(klass)->activate = lrs_research_module_activate;
	LRS_MODULE_CLASS(klass)->deactivate = lrs_research_module_deactivate;

	/**
	 * LrsResearchModule::run-started:
	 * @self: the module
	 * @run: (type GObject): the #LrsResearchRun that started
	 *
	 * Emitted for every run, whatever started it (LQL, the web page), so
	 * a host can follow its "changed" signal: the CLI shows progress.
	 */
	signals[SIGNAL_RUN_STARTED] = g_signal_new("run-started", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                           NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_OBJECT);
}

static void
lrs_research_module_init(LrsResearchModule *self)
{
	lrs_module_set_info(LRS_MODULE(self), "research",
	                    "Research mode: search, read the pages, a cited answer (ai-glib)", LRS_VERSION_STRING);
	/* installing the module never turns it on: modules.research.enabled: true */
	lrs_module_set_opt_in(LRS_MODULE(self), TRUE);
	settings_defaults(&self->settings);
	self->runs = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, web_run_free);
	self->rates = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
}
