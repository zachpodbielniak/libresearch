/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* index-module.c - the personal index: pages libresearch read, searchable */

#include <libresearch.h>
#include <string.h>

#include "index-engine.h"
#include "index-module.h"
#include "index-store.h"

/*
 * The "index" module (built with `make INDEX=1`, opt-in:
 * modules.index.enabled) keeps a local full-text index of the pages
 * libresearch reads and makes it an engine of its own.
 *
 * Capture: with auto_save (the default) every page the context reads is
 * saved, whoever asked for it (`libresearch fetch`, /api/v1/fetch, the
 * ai module's summaries and deep research), through LrsContext::page-read.
 * With save_button each result on the results page gets a "save" button
 * (an LrsWebExtension result action) that reads the page and saves it
 * on purpose. Clicks on results are never seen: links go straight to the
 * page, as they always have.
 *
 * Search: the engine "index" (index-engine.c) answers web, news and
 * code searches from the index, ranked with the other engines.
 *
 * Upkeep: automatically saved pages are pruned by age and count every
 * hour; pages saved on purpose stay until forgotten. The CLI drives the
 * action signals "stats", "forget", "purge" and "save-page"
 * (`libresearch index ...`).
 */

/* ------------------------------------------------------------------------ */
/* Settings (modules.index)                                                 */
/* ------------------------------------------------------------------------ */

typedef struct
{
	gchar     *path;          /* "" = $XDG_DATA_HOME/libresearch/index.db */
	gboolean   auto_save;
	gboolean   save_button;
	gint64     max_pages;     /* automatically saved pages kept; 0 no limit */
	gint64     max_age_days;  /* for automatically saved pages; 0 forever */
	gint64     max_chars;     /* text kept per page */
	gint64     results;       /* results per page from the engine */
	gchar    **exclude;       /* hosts never saved (and their subdomains) */
	gboolean   allow_public;
} Settings;

static void
settings_clear(
	Settings  *s
){
	g_free(s->path);
	g_strfreev(s->exclude);
	memset(s, 0, sizeof *s);
}

static void
settings_defaults(
	Settings  *s
){
	settings_clear(s);
	s->path = g_strdup("");
	s->auto_save = TRUE;
	s->save_button = FALSE;
	s->max_pages = 10000;
	s->max_age_days = 365;
	s->max_chars = 50000;
	s->results = 10;
	s->exclude = g_new0(gchar *, 1);
}

struct _LrsIndexModule
{
	LrsModule        parent_instance;
	Settings         settings;
	LrsContext      *context;      /* borrowed while active */
	LrsIndexStore   *store;
	LrsEngine       *engine;       /* the engine "index", made once */
	gulong           page_read_id;
	guint            prune_id;
};

enum
{
	SIGNAL_SAVE_PAGE,
	SIGNAL_FORGET,
	SIGNAL_PURGE,
	SIGNAL_STATS,
	SIGNAL_GET_PAGE,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void engine_provider_init(LrsEngineProviderInterface *iface);
static void web_extension_init(LrsWebExtensionInterface *iface);
static void lql_source_init(LqlSourceInterface *iface);
static void function_provider_init(LqlFunctionProviderInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LrsIndexModule, lrs_index_module, LRS_TYPE_MODULE,
	G_IMPLEMENT_INTERFACE(LRS_TYPE_ENGINE_PROVIDER, engine_provider_init)
	G_IMPLEMENT_INTERFACE(LQL_TYPE_SOURCE, lql_source_init)
	G_IMPLEMENT_INTERFACE(LQL_TYPE_FUNCTION_PROVIDER, function_provider_init)
	G_IMPLEMENT_INTERFACE(LRS_TYPE_WEB_EXTENSION, web_extension_init))

/* ------------------------------------------------------------------------ */
/* Saving                                                                   */
/* ------------------------------------------------------------------------ */

/* TRUE when @url's host is in exclude (or below one of its hosts). */
static gboolean
excluded(
	LrsIndexModule  *self,
	const gchar     *url
){
	g_autofree gchar *raw = lrs_url_get_host(url);
	g_autofree gchar *host = raw != NULL ? g_ascii_strdown(raw, -1) : NULL;
	guint i;

	if (host == NULL)
		return TRUE;
	for (i = 0; self->settings.exclude[i] != NULL; i++) {
		const gchar *name = self->settings.exclude[i];
		gsize hl = strlen(host);
		gsize nl = strlen(name);

		if (g_ascii_strcasecmp(host, name) == 0 ||
		    (hl > nl && host[hl - nl - 1] == '.' && g_ascii_strcasecmp(host + hl - nl, name) == 0))
			return TRUE;
	}
	return FALSE;
}

/* Saves one read page; FALSE (with a reason) when it is not saved. */
static gboolean
save_page(
	LrsIndexModule    *self,
	LrsExtractResult  *page,
	LrsIndexOrigin     origin,
	GError           **error
){
	g_autofree gchar *body = NULL;

	if (self->store == NULL) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_MODULE, "the personal index is not active");
		return FALSE;
	}
	if (page == NULL || page->url == NULL || !lrs_url_is_http(page->url)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT, "only http(s) pages are indexed");
		return FALSE;
	}
	if (excluded(self, page->url)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_FORBIDDEN, "%s is excluded from the personal index",
		            page->url);
		return FALSE;
	}
	body = page->text != NULL ? lrs_text_truncate(page->text, (glong)self->settings.max_chars) : NULL;
	if (!lrs_index_store_put(self->store, "web", page->url, page->title, page->description, body, origin,
	                         error))
		return FALSE;
	g_debug("index: saved %s (%s)", page->url, origin == LRS_INDEX_ORIGIN_SAVE ? "on purpose" : "read");
	return TRUE;
}

/* LrsContext::page-read: every page libresearch read, with auto_save. */
static void
on_page_read(
	LrsContext        *context,
	LrsExtractResult  *page,
	gpointer           user_data
){
	LrsIndexModule *self = user_data;
	g_autoptr(GError) error = NULL;

	(void)context;
	if (!self->settings.auto_save)
		return;
	if (!save_page(self, page, LRS_INDEX_ORIGIN_AUTO, &error) &&
	    !g_error_matches(error, LRS_ERROR, LRS_ERROR_FORBIDDEN))
		g_message("index: %s not saved: %s", page->url != NULL ? page->url : "page", error->message);
}

/* Hourly (and at start): the age and count limits for automatic saves. */
static gboolean
prune(
	gpointer  user_data
){
	LrsIndexModule *self = user_data;
	g_autoptr(GError) error = NULL;
	gint removed;

	if (self->store == NULL)
		return G_SOURCE_CONTINUE;
	removed = lrs_index_store_prune(self->store, self->settings.max_age_days * 86400,
	                                self->settings.max_pages, &error);
	if (removed < 0)
		g_message("index: pruning failed: %s", error->message);
	else if (removed > 0)
		g_debug("index: pruned %d pages", removed);
	return G_SOURCE_CONTINUE;
}

/* ------------------------------------------------------------------------ */
/* Action signals (the CLI)                                                 */
/* ------------------------------------------------------------------------ */

static gboolean
real_save_page(
	LrsIndexModule    *self,
	LrsExtractResult  *page
){
	g_autoptr(GError) error = NULL;

	if (!save_page(self, page, LRS_INDEX_ORIGIN_SAVE, &error)) {
		g_message("index: not saved: %s", error->message);
		return FALSE;
	}
	return TRUE;
}

static gint
real_forget(
	LrsIndexModule  *self,
	const gchar     *target
){
	g_autoptr(GError) error = NULL;
	gint removed;

	if (self->store == NULL || target == NULL)
		return -1;
	removed = lrs_index_store_forget(self->store, target, &error);
	if (removed < 0)
		g_message("index: forget failed: %s", error->message);
	return removed;
}

static gint
real_purge(
	LrsIndexModule  *self
){
	g_autoptr(GError) error = NULL;
	gint removed;

	if (self->store == NULL)
		return -1;
	removed = lrs_index_store_purge(self->store, &error);
	if (removed < 0)
		g_message("index: purge failed: %s", error->message);
	return removed;
}

static LrsExtractResult *
real_get_page(
	LrsIndexModule  *self,
	const gchar     *url,
	gint64           max_age_seconds
){
	if (self->store == NULL || url == NULL)
		return NULL;
	return lrs_index_store_get(self->store, url, max_age_seconds);
}

static gchar *
real_stats(
	LrsIndexModule  *self
){
	gint64 saved = 0;
	gint64 total;

	if (self->store == NULL)
		return NULL;
	total = lrs_index_store_count(self->store, &saved);
	return g_strdup_printf("%" G_GINT64_FORMAT " page%s (%" G_GINT64_FORMAT " saved on purpose) in %s",
	                       total, total == 1 ? "" : "s", saved, lrs_index_store_get_path(self->store));
}

/* ------------------------------------------------------------------------ */
/* LrsEngineProvider                                                        */
/* ------------------------------------------------------------------------ */

static GPtrArray *
get_engines(
	LrsEngineProvider  *provider
){
	LrsIndexModule *self = LRS_INDEX_MODULE(provider);
	GPtrArray *engines = g_ptr_array_new_with_free_func(g_object_unref);

	if (self->engine == NULL)
		self->engine = lrs_index_engine_new(self->store, (guint)self->settings.results);
	else
		lrs_index_engine_set_store(LRS_INDEX_ENGINE(self->engine), self->store);
	g_ptr_array_add(engines, g_object_ref(self->engine));
	return engines;
}

static void
engine_provider_init(LrsEngineProviderInterface *iface)
{
	iface->get_engines = get_engines;
}

/* ------------------------------------------------------------------------ */
/* LrsWebExtension: the "save" button                                       */
/* ------------------------------------------------------------------------ */

static const gchar *
get_mount(
	LrsWebExtension  *ext
){
	(void)ext;
	return "index";
}

static const gchar saved_html[] =
	"<span class=\"index-saved\" title=\"In your personal index\">saved</span>";

static gchar *
render_result_actions(
	LrsWebExtension  *ext,
	LrsResult        *result,
	LrsWebRequest    *page
){
	LrsIndexModule *self = LRS_INDEX_MODULE(ext);
	g_autofree gchar *url = NULL;

	if (!self->settings.save_button || self->store == NULL || !lrs_url_is_http(result->url) ||
	    excluded(self, result->url))
		return NULL;
	if (lrs_result_has_engine(result, "index") || lrs_index_store_has(self->store, result->url))
		return g_strdup(saved_html);
	url = lrs_text_escape_html(result->url);
	return g_strdup_printf(
		"<form class=\"index-save\" method=\"post\" action=\"%s/save\" hx-post=\"%s/save\" hx-swap=\"outerHTML\">"
		"<input type=\"hidden\" name=\"url\" value=\"%s\">"
		"<button type=\"submit\" title=\"Read this page and save it to your personal index\">save</button>"
		"</form>", page->mount_url, page->mount_url, url);
}

static gchar *
get_css(
	LrsWebExtension  *ext
){
	(void)ext;
	return g_strdup(
		".index-save { display: inline; margin: 0; }\n"
		".index-save button { padding: 0 0.5rem; font: inherit; font-size: 0.75rem; cursor: pointer;"
		" color: var(--overlay1); background: transparent; border: 1px solid var(--surface1);"
		" border-radius: 999px; }\n"
		".index-save button:hover { color: var(--accent); border-color: var(--accent); }\n"
		".index-saved { color: var(--green); }\n"
		".index-error { color: var(--red); }\n");
}

typedef struct
{
	LrsIndexModule  *self;
	GTask           *task;
} SaveJob;

static LrsWebReply *
reply_error(
	guint         status,
	const gchar  *message
){
	g_autofree gchar *escaped = lrs_text_escape_html(message);
	g_autofree gchar *html = g_strdup_printf("<span class=\"index-error\" title=\"%s\">not saved</span>", escaped);

	return lrs_web_reply_new(status, NULL, html);
}

static void
on_save_fetched(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	SaveJob *job = user_data;
	g_autoptr(LrsExtractResult) page = NULL;
	g_autoptr(GError) error = NULL;
	LrsWebReply *reply;

	page = lrs_context_fetch_finish(LRS_CONTEXT(source), result, &error);
	if (page == NULL)
		reply = reply_error(502, error->message);
	else if (!save_page(job->self, page, LRS_INDEX_ORIGIN_SAVE, &error))
		reply = reply_error(g_error_matches(error, LRS_ERROR, LRS_ERROR_FORBIDDEN) ? 403 : 500, error->message);
	else
		reply = lrs_web_reply_new_html(saved_html);
	g_task_return_pointer(job->task, reply, (GDestroyNotify)lrs_web_reply_unref);
	g_object_unref(job->task);
	g_object_unref(job->self);
	g_free(job);
}

static void
handle_async(
	LrsWebExtension      *ext,
	LrsWebRequest        *request,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	LrsIndexModule *self = LRS_INDEX_MODULE(ext);
	g_autoptr(GTask) task = g_task_new(ext, cancellable, callback, user_data);
	const gchar *url = lrs_web_request_get_param(request, "url");
	SaveJob *job;

	if (g_strcmp0(request->action, "save") != 0) {
		g_task_return_pointer(task, reply_error(404, "unknown action"), (GDestroyNotify)lrs_web_reply_unref);
		return;
	}
	if (g_strcmp0(request->method, "POST") != 0) {
		g_task_return_pointer(task, reply_error(405, "use POST"), (GDestroyNotify)lrs_web_reply_unref);
		return;
	}
	if (!self->settings.save_button || self->context == NULL || self->store == NULL) {
		g_task_return_pointer(task, reply_error(404, "the save button is turned off"),
		                      (GDestroyNotify)lrs_web_reply_unref);
		return;
	}
	if (url == NULL || !lrs_url_is_http(url) || strlen(url) > 4096) {
		g_task_return_pointer(task, reply_error(400, "an http(s) URL is required"),
		                      (GDestroyNotify)lrs_web_reply_unref);
		return;
	}
	if (excluded(self, url)) {
		g_task_return_pointer(task, reply_error(403, "this site is excluded from the personal index"),
		                      (GDestroyNotify)lrs_web_reply_unref);
		return;
	}
	/* read it through the SSRF guard, then save it on purpose */
	job = g_new0(SaveJob, 1);
	job->self = g_object_ref(self);
	job->task = g_steal_pointer(&task);
	lrs_context_fetch_async(self->context, url, cancellable, on_save_fetched, job);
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
	iface->get_css = get_css;
	iface->handle_async = handle_async;
	iface->handle_finish = handle_finish;
	iface->render_result_actions = render_result_actions;
}

/* ------------------------------------------------------------------------ */
/* LQL: fetch personal_index, in_personal_index()                           */
/* ------------------------------------------------------------------------ */

/*
 *   fetch personal_index, match: "gobject signals"[, limit: 100]
 *       the index's full-text matches as search rows (url, title, snippet,
 *       host, ...; extra.indexed, extra.saved, extra.source)
 *   in_personal_index([url]) -> Boolean
 *       whether the row's url (or url) is in the index
 *
 * The index is local: nothing leaves the machine, so neither is limited
 * like the model functions.
 */

#define LQL_SOURCE_NAME "personal_index"
#define LQL_DEFAULT_LIMIT (50)
#define LQL_MAX_LIMIT (1000)

static const gchar *
lql_get_name(
	LqlSource  *source
){
	(void)source;
	return LQL_SOURCE_NAME;
}

static GPtrArray *
lql_get_columns(
	LqlSource  *source
){
	(void)source;
	return lrs_lql_search_columns();
}

static void
on_lql_pages_read(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	g_autoptr(GTask) task = user_data;
	g_autoptr(GError) error = NULL;
	LqlTable *table;

	(void)source;
	table = lrs_lql_read_pages_finish(result, &error);
	if (table == NULL) {
		g_task_return_error(task, g_steal_pointer(&error));
		return;
	}
	g_task_return_pointer(task, table, (GDestroyNotify)lql_table_unref);
}

static gint64
lql_get_extra_time_ms(
	LqlSource        *source,
	LqlFetchRequest  *request
){
	LrsIndexModule *self = LRS_INDEX_MODULE(source);

	return self->context != NULL ? lrs_lql_read_pages_extra_time_ms(self->context, request) : 0;
}

static void
lql_fetch_async(
	LqlSource            *source,
	LqlFetchRequest      *request,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	LrsIndexModule *self = LRS_INDEX_MODULE(source);
	g_autoptr(GTask) task = g_task_new(source, cancellable, callback, user_data);
	g_autoptr(GPtrArray) results = NULL;
	g_autoptr(LqlTable) table = NULL;
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) names = lql_fetch_request_list_params(request);
	LqlValue *match = lql_fetch_request_get_param(request, "match");
	LqlValue *limit_value = lql_fetch_request_get_param(request, "limit");
	gint64 limit = LQL_DEFAULT_LIMIT;
	guint i;

	g_task_set_source_tag(task, lql_fetch_async);
	for (i = 0; names != NULL && names[i] != NULL; i++) {
		if (strcmp(names[i], "match") != 0 && strcmp(names[i], "limit") != 0) {
			g_task_return_new_error(task, LQL_ERROR, LQL_ERROR_ARGUMENT,
			                        "fetch personal_index: unknown parameter %s (known: match, limit)", names[i]);
			return;
		}
	}
	if (match == NULL || lql_value_get_value_type(match) != LQL_VALUE_TYPE_STRING ||
	    *lql_value_get_string(match) == '\0') {
		g_task_return_new_error(task, LQL_ERROR, LQL_ERROR_ARGUMENT,
		                        "fetch personal_index needs the words to match: "
		                        "fetch personal_index, match: \"gobject signals\"");
		return;
	}
	if (limit_value != NULL && !lql_value_is_null(limit_value)) {
		if (lql_value_get_value_type(limit_value) != LQL_VALUE_TYPE_INT || lql_value_get_int(limit_value) < 1 ||
		    lql_value_get_int(limit_value) > LQL_MAX_LIMIT) {
			g_task_return_new_error(task, LQL_ERROR, LQL_ERROR_ARGUMENT,
			                        "fetch personal_index: limit must be an Int from 1 to %d", LQL_MAX_LIMIT);
			return;
		}
		limit = lql_value_get_int(limit_value);
	}
	if (lql_fetch_request_get_limit(request) > 0 && lql_fetch_request_get_limit(request) < limit)
		limit = lql_fetch_request_get_limit(request);
	if (self->store == NULL) {
		g_task_return_new_error(task, LQL_ERROR, LQL_ERROR_SOURCE, "the personal index is not open");
		return;
	}

	/* SQLite FTS5 answers at once; the result is still delivered async */
	results = lrs_index_store_search(self->store, lql_value_get_string(match), (guint)limit, 0, &error);
	if (results == NULL) {
		g_task_return_new_error(task, LQL_ERROR, LQL_ERROR_SOURCE, "personal index: %s", error->message);
		return;
	}
	table = lrs_lql_search_table_new();
	for (i = 0; i < results->len; i++)
		lql_table_take_row(table, lrs_lql_search_row(g_ptr_array_index(results, i)));
	if (self->context == NULL) {
		g_task_return_pointer(task, g_steal_pointer(&table), (GDestroyNotify)lql_table_unref);
		return;
	}
	/* page_content, when the query names it: the same reader as search */
	lrs_lql_read_pages_async(self->context, request, table, cancellable, on_lql_pages_read, g_steal_pointer(&task));
}

static LqlTable *
lql_fetch_finish(
	LqlSource     *source,
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, source), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

static gboolean
lql_accepts_limit(
	LqlSource        *source,
	LqlFetchRequest  *request
){
	(void)source;
	return lql_fetch_request_get_limit(request) <= LQL_MAX_LIMIT;
}

static void
lql_source_init(LqlSourceInterface *iface)
{
	iface->get_name = lql_get_name;
	iface->get_columns = lql_get_columns;
	iface->accepts_limit = lql_accepts_limit;
	iface->fetch_async = lql_fetch_async;
	iface->fetch_finish = lql_fetch_finish;
	iface->get_extra_time_ms = lql_get_extra_time_ms;
}

/* in_personal_index([url]): the argument, or the row's url column. */
static LqlValue *
in_personal_index(
	LqlFunctionCall  *call,
	gpointer          user_data,
	GError          **error
){
	LrsIndexModule *self = user_data;
	LqlValue *arg = lql_function_call_get_n_args(call) > 0 ? lql_function_call_get_arg(call, 0) : NULL;
	LqlRecord *row = lql_function_call_get_row(call);
	LqlValue *url = arg != NULL ? arg : row != NULL ? lql_record_get(row, "url") : NULL;

	(void)error;
	if (url == NULL || lql_value_get_value_type(url) != LQL_VALUE_TYPE_STRING || self->store == NULL)
		return lql_value_new_null();
	return lql_value_new_boolean(lrs_index_store_has(self->store, lql_value_get_string(url)));
}

static GPtrArray *
get_functions(
	LqlFunctionProvider  *provider
){
	static const LqlValueType args[] = { LQL_VALUE_TYPE_STRING };
	LrsIndexModule *self = LRS_INDEX_MODULE(provider);
	GPtrArray *functions = g_ptr_array_new_with_free_func((GDestroyNotify)lql_function_unref);
	LqlFunction *f;

	f = lql_function_new_scalar("in_personal_index", LQL_VALUE_TYPE_BOOLEAN, in_personal_index,
	                            g_object_ref(self), g_object_unref);
	lql_function_set_arguments(f, 0, 1, args, 1);
	lql_function_set_flags(f, LQL_FUNCTION_FLAG_NEEDS_ROW | LQL_FUNCTION_FLAG_VOLATILE);
	lql_function_set_doc(f, "in_personal_index([url: String]) -> Boolean",
	                     "whether the row's url (or url) is saved in the personal index");
	lql_function_set_category(f, "index");
	g_ptr_array_add(functions, f);
	return functions;
}

static void
function_provider_init(LqlFunctionProviderInterface *iface)
{
	iface->get_functions = get_functions;
}

/* ------------------------------------------------------------------------ */
/* LrsModule                                                                */
/* ------------------------------------------------------------------------ */

static gboolean
read_bool(
	YamlMapping  *config,
	const gchar  *key,
	gboolean     *out,
	GError      **error
){
	const gchar *text = yaml_mapping_get_string_member(config, key);

	if (text == NULL)
		return TRUE;
	if (g_ascii_strcasecmp(text, "true") == 0 || g_ascii_strcasecmp(text, "yes") == 0 ||
	    g_ascii_strcasecmp(text, "on") == 0) {
		*out = TRUE;
		return TRUE;
	}
	if (g_ascii_strcasecmp(text, "false") == 0 || g_ascii_strcasecmp(text, "no") == 0 ||
	    g_ascii_strcasecmp(text, "off") == 0) {
		*out = FALSE;
		return TRUE;
	}
	g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "modules.index.%s must be true or false", key);
	return FALSE;
}

static gboolean
read_int(
	YamlMapping  *config,
	const gchar  *key,
	gint64        min,
	gint64        max,
	gint64       *out,
	GError      **error
){
	const gchar *text = yaml_mapping_get_string_member(config, key);
	gchar *end = NULL;
	gint64 value;

	if (text == NULL)
		return TRUE;
	value = g_ascii_strtoll(text, &end, 10);
	if (end == text || *end != '\0' || value < min || value > max) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
		            "modules.index.%s must be an integer from %" G_GINT64_FORMAT " to %" G_GINT64_FORMAT,
		            key, min, max);
		return FALSE;
	}
	*out = value;
	return TRUE;
}

/* exclude: a list of host names */
static gboolean
read_exclude(
	YamlMapping  *config,
	gchar      ***out,
	GError      **error
){
	YamlSequence *list;
	GPtrArray *hosts;
	guint i;

	if (yaml_mapping_get_member(config, "exclude") == NULL)
		return TRUE;
	list = yaml_mapping_get_sequence_member(config, "exclude");
	if (list == NULL) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
		            "modules.index.exclude must be a list of host names, e.g. [mail.example.org]");
		return FALSE;
	}
	hosts = g_ptr_array_new();
	for (i = 0; i < yaml_sequence_get_length(list); i++) {
		const gchar *name = yaml_sequence_get_string_element(list, i);

		if (name == NULL || name[0] == '\0' || strpbrk(name, "/:?# ") != NULL) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "modules.index.exclude: '%s' is not a host name", name != NULL ? name : "");
			g_ptr_array_free(hosts, TRUE);
			return FALSE;
		}
		g_ptr_array_add(hosts, g_ascii_strdown(name, -1));
	}
	g_ptr_array_add(hosts, NULL);
	g_strfreev(*out);
	*out = (gchar **)g_ptr_array_free(hosts, FALSE);
	return TRUE;
}

static gboolean
lrs_index_module_configure(
	LrsModule    *module,
	YamlMapping  *config,
	GError      **error
){
	LrsIndexModule *self = LRS_INDEX_MODULE(module);
	static const gchar * const known[] = {
		"enabled", "path", "auto_save", "save_button", "max_pages", "max_age_days", "max_chars",
		"results", "exclude", "allow_public", NULL
	};
	Settings s = { 0 };
	g_autoptr(GList) members = NULL;
	GList *l;

	settings_defaults(&s);
	if (config != NULL) {
		members = yaml_mapping_get_members(config);
		for (l = members; l != NULL; l = l->next) {
			if (!g_strv_contains(known, l->data)) {
				g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "modules.index: unknown key '%s'",
				            (const gchar *)l->data);
				settings_clear(&s);
				return FALSE;
			}
		}
		if (yaml_mapping_get_string_member(config, "path") != NULL) {
			g_free(s.path);
			s.path = g_strdup(yaml_mapping_get_string_member(config, "path"));
		}
		if (!read_bool(config, "auto_save", &s.auto_save, error) ||
		    !read_bool(config, "save_button", &s.save_button, error) ||
		    !read_int(config, "max_pages", 0, G_GINT64_CONSTANT(100000000), &s.max_pages, error) ||
		    !read_int(config, "max_age_days", 0, 36500, &s.max_age_days, error) ||
		    !read_int(config, "max_chars", 500, 1000000, &s.max_chars, error) ||
		    !read_int(config, "results", 1, 50, &s.results, error) ||
		    !read_exclude(config, &s.exclude, error) ||
		    !read_bool(config, "allow_public", &s.allow_public, error)) {
			settings_clear(&s);
			return FALSE;
		}
	}
	settings_clear(&self->settings);
	self->settings = s;
	return TRUE;
}

/* The database file: path (~/ expanded) or the XDG data directory. */
static gchar *
resolve_path(
	const gchar  *path
){
	if (path[0] == '\0')
		return g_build_filename(g_get_user_data_dir(), "libresearch", "index.db", NULL);
	if (g_str_has_prefix(path, "~/"))
		return g_build_filename(g_get_home_dir(), path + 2, NULL);
	return g_strdup(path);
}

static gboolean
lrs_index_module_activate(
	LrsModule   *module,
	LrsContext  *context,
	GError     **error
){
	LrsIndexModule *self = LRS_INDEX_MODULE(module);
	g_autofree gchar *path = resolve_path(self->settings.path);

	/* one index for every visitor would show each what the others read */
	if (lrs_config_get_bool(lrs_context_get_config(context), "server.public") && !self->settings.allow_public) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_FORBIDDEN,
		            "the index module does not run on a server.public instance unless "
		            "modules.index.allow_public is true");
		return FALSE;
	}
	g_clear_object(&self->store);
	self->store = lrs_index_store_open(path, error);
	if (self->store == NULL)
		return FALSE;
	if (self->engine != NULL)
		lrs_index_engine_set_store(LRS_INDEX_ENGINE(self->engine), self->store);
	self->context = context;
	self->page_read_id = g_signal_connect(context, "page-read", G_CALLBACK(on_page_read), self);
	prune(self);
	self->prune_id = g_timeout_add_seconds(3600, prune, self);
	g_message("index: personal index at %s (%s%s)", path, self->settings.auto_save ? "saving pages read" :
	          "not saving automatically", self->settings.save_button ? ", save button" : "");
	return TRUE;
}

static void
lrs_index_module_deactivate(
	LrsModule  *module
){
	LrsIndexModule *self = LRS_INDEX_MODULE(module);

	if (self->page_read_id != 0 && self->context != NULL)
		g_signal_handler_disconnect(self->context, self->page_read_id);
	self->page_read_id = 0;
	if (self->prune_id != 0)
		g_source_remove(self->prune_id);
	self->prune_id = 0;
	if (self->engine != NULL)
		lrs_index_engine_set_store(LRS_INDEX_ENGINE(self->engine), NULL);
	g_clear_object(&self->store);
	self->context = NULL;
}

static void
lrs_index_module_finalize(GObject *object)
{
	LrsIndexModule *self = LRS_INDEX_MODULE(object);

	if (self->prune_id != 0)
		g_source_remove(self->prune_id);
	g_clear_object(&self->engine);
	g_clear_object(&self->store);
	settings_clear(&self->settings);
	G_OBJECT_CLASS(lrs_index_module_parent_class)->finalize(object);
}

static void
lrs_index_module_class_init(LrsIndexModuleClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = lrs_index_module_finalize;
	LRS_MODULE_CLASS(klass)->configure = lrs_index_module_configure;
	LRS_MODULE_CLASS(klass)->activate = lrs_index_module_activate;
	LRS_MODULE_CLASS(klass)->deactivate = lrs_index_module_deactivate;

	/**
	 * LrsIndexModule::save-page:
	 * @self: the module
	 * @page: a page read with lrs_context_fetch_async()
	 *
	 * Saves @page on purpose (never pruned). Returns %TRUE when saved.
	 */
	signals[SIGNAL_SAVE_PAGE] = g_signal_new_class_handler("save-page", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST | G_SIGNAL_ACTION, G_CALLBACK(real_save_page), NULL, NULL, NULL,
		G_TYPE_BOOLEAN, 1, LRS_TYPE_EXTRACT_RESULT);

	/**
	 * LrsIndexModule::forget:
	 * @self: the module
	 * @target: a URL, or a host name (with its subdomains)
	 *
	 * Returns: the pages removed, -1 on failure
	 */
	signals[SIGNAL_FORGET] = g_signal_new_class_handler("forget", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST | G_SIGNAL_ACTION, G_CALLBACK(real_forget), NULL, NULL, NULL,
		G_TYPE_INT, 1, G_TYPE_STRING);

	/**
	 * LrsIndexModule::purge:
	 * @self: the module
	 *
	 * Removes every page and compacts the database.
	 *
	 * Returns: the pages removed, -1 on failure
	 */
	signals[SIGNAL_PURGE] = g_signal_new_class_handler("purge", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST | G_SIGNAL_ACTION, G_CALLBACK(real_purge), NULL, NULL, NULL,
		G_TYPE_INT, 0);

	/**
	 * LrsIndexModule::stats:
	 * @self: the module
	 *
	 * Returns: (transfer full): one line: pages, saved on purpose, file
	 */
	signals[SIGNAL_STATS] = g_signal_new_class_handler("stats", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST | G_SIGNAL_ACTION, G_CALLBACK(real_stats), NULL, NULL, NULL,
		G_TYPE_STRING, 0);

	/**
	 * LrsIndexModule::get-page:
	 * @self: the module
	 * @url: a page's URL
	 * @max_age_seconds: the oldest copy accepted; 0 for any age
	 *
	 * An indexed copy of a page, for modules that would otherwise fetch
	 * it again (research).
	 *
	 * Returns: (transfer full) (nullable): the page, %NULL when it is not
	 *   indexed or too old
	 */
	signals[SIGNAL_GET_PAGE] = g_signal_new_class_handler("get-page", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST | G_SIGNAL_ACTION, G_CALLBACK(real_get_page), NULL, NULL, NULL,
		LRS_TYPE_EXTRACT_RESULT, 2, G_TYPE_STRING, G_TYPE_INT64);
}

static void
lrs_index_module_init(LrsIndexModule *self)
{
	lrs_module_set_info(LRS_MODULE(self), "index",
	                    "Personal index: pages libresearch read, searchable as an engine (SQLite FTS5)",
	                    LRS_VERSION_STRING);
	/* installing the module never turns it on: modules.index.enabled: true */
	lrs_module_set_opt_in(LRS_MODULE(self), TRUE);
	settings_defaults(&self->settings);
}
