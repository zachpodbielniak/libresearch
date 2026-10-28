/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* web-api.c - the /api/v1 REST API and the SearXNG-compatible endpoint */

#include "web-app.h"

#include <string.h>

/*
 * Every API route answers JSON by default and reports errors as
 * {"error": {"code", "message"}} with a matching HTTP status. Search-style
 * routes run asynchronously: the handler pauses the SoupServerMessage,
 * returns a "streaming" response so htmx-glib leaves the message alone,
 * and the completion callback writes and unpauses it.
 *
 * Authentication, CORS and rate limiting are middleware (web-app.c), so
 * every route here is covered by them without repeating checks.
 */

typedef struct
{
	WebApp             *app;
	SoupServerMessage  *message;
	LrsOutputFormat     format;
	gboolean            searxng;
	gchar             **fields;
	gchar              *self_url;
	glong               max_chars;
} ApiJob;

static ApiJob *
api_job_new(
	WebApp       *app,
	HtmxRequest  *request
){
	ApiJob *job = g_new0(ApiJob, 1);

	job->app = app;
	job->message = g_object_ref(htmx_request_get_message(request));
	job->format = LRS_OUTPUT_FORMAT_JSON;
	return job;
}

static void
api_job_free(
	ApiJob  *job
){
	g_object_unref(job->message);
	g_strfreev(job->fields);
	g_free(job->self_url);
	g_free(job);
}

static const gchar *
content_type_for_format(
	LrsOutputFormat  format
){
	switch (format) {
	case LRS_OUTPUT_FORMAT_YAML:  return "application/yaml; charset=utf-8";
	case LRS_OUTPUT_FORMAT_CSV:   return "text/csv; charset=utf-8";
	case LRS_OUTPUT_FORMAT_RSS:   return "application/rss+xml; charset=utf-8";
	case LRS_OUTPUT_FORMAT_JSONL: return "application/jsonl; charset=utf-8";
	case LRS_OUTPUT_FORMAT_PLAIN: return "text/plain; charset=utf-8";
	case LRS_OUTPUT_FORMAT_JSON:
	default:                      return "application/json; charset=utf-8";
	}
}

static void
finish_error(
	ApiJob        *job,
	const GError  *error
){
	g_autoptr(JsonNode) node = lrs_error_to_json(error);
	g_autofree gchar *text = lrs_json_to_string(node, FALSE);

	web_finish_message(job->message, web_status_for_error(error),
	                   "application/json; charset=utf-8", text, strlen(text));
}

static void
finish_json(
	ApiJob    *job,
	JsonNode  *node
){
	g_autofree gchar *text = NULL;

	if (job->format == LRS_OUTPUT_FORMAT_YAML)
		text = lrs_json_to_yaml(node);
	else
		text = lrs_json_to_string(node, FALSE);
	web_finish_message(job->message, 200, content_type_for_format(job->format), text, strlen(text));
}

/* Parses ?format= and ?fields=; FALSE with a ready error response. */
static gboolean
parse_output_params(
	HtmxRequest    *request,
	ApiJob         *job,
	HtmxResponse  **out_error
){
	const gchar *format = htmx_request_get_query_param(request, "format");
	const gchar *fields = htmx_request_get_query_param(request, "fields");
	g_autoptr(GError) error = NULL;

	if (format != NULL && format[0] != '\0' && !lrs_output_format_from_string(format, &job->format)) {
		*out_error = web_json_error(400, "invalid_argument",
		                            "format must be json, jsonl, yaml, csv, rss or plain");
		return FALSE;
	}
	if (fields != NULL && fields[0] != '\0') {
		guint i;

		job->fields = g_strsplit(fields, ",", -1);
		for (i = 0; job->fields[i] != NULL; i++)
			g_strstrip(job->fields[i]);
		if (!lrs_serialize_validate_fields((const gchar * const *)job->fields, &error)) {
			*out_error = web_json_error(400, "invalid_argument", error->message);
			return FALSE;
		}
	}
	return TRUE;
}

/* ------------------------------------------------------------------------ */
/* Search                                                                   */
/* ------------------------------------------------------------------------ */

static void
on_search_done(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	ApiJob *job = user_data;
	g_autoptr(LrsSearchResponse) response = NULL;
	g_autoptr(GError) error = NULL;

	response = lrs_search_service_search_finish(LRS_SEARCH_SERVICE(source), result, &error);
	if (response == NULL) {
		finish_error(job, error);
	} else if (job->searxng) {
		g_autoptr(JsonNode) node = lrs_search_response_to_searxng_json(response);

		finish_json(job, node);
	} else {
		g_autofree gchar *text = lrs_serialize_response(response, job->format,
		                                                (const gchar * const *)job->fields,
		                                                job->self_url);

		web_finish_message(job->message, 200, content_type_for_format(job->format),
		                   text, strlen(text));
	}
	api_job_free(job);
}

static HtmxResponse *
start_search(
	WebApp       *app,
	HtmxRequest  *request,
	gboolean      searxng
){
	g_autoptr(WebPrefs) prefs = web_prefs_from_request(app, request);
	g_autoptr(LrsQuery) query = NULL;
	g_autoptr(LrsLens) lens = NULL;
	g_autoptr(GError) error = NULL;
	HtmxResponse *bad = NULL;
	ApiJob *job;

	query = web_query_from_request(app, request, prefs, FALSE, &error);
	if (query == NULL)
		return web_json_error(400, "invalid_argument", error->message);
	job = api_job_new(app, request);
	job->searxng = searxng;
	if (!searxng && !parse_output_params(request, job, &bad)) {
		api_job_free(job);
		return bad;
	}
	if (searxng) {
		const gchar *format = htmx_request_get_query_param(request, "format");

		/* SearXNG's csv and rss shapes map onto ours */
		if (g_strcmp0(format, "csv") == 0 || g_strcmp0(format, "rss") == 0) {
			job->searxng = FALSE;
			(void)lrs_output_format_from_string(format, &job->format);
		}
	}
	{
		g_autofree gchar *base = web_base_url(app, request);
		g_autofree gchar *escaped = g_uri_escape_string(query->text, NULL, FALSE);

		job->self_url = g_strdup_printf("%s/search?q=%s", base, escaped);
	}
	lens = web_lens_for(app, prefs);
	soup_server_message_pause(job->message);
	lrs_search_service_search_async(app->service, query, lens, NULL, on_search_done, job);
	return htmx_response_new_streaming();
}

static HtmxResponse *
handle_search(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	(void)params;
	return start_search(user_data, request, FALSE);
}

/**
 * web_api_searxng_search:
 * @app: the application
 * @request: a /search request with format=json|csv|rss
 *
 * Answers in SearXNG's response shape (api.searxng_compat).
 *
 * Returns: (transfer full): the response
 */
HtmxResponse *
web_api_searxng_search(
	WebApp       *app,
	HtmxRequest  *request
){
	return start_search(app, request, TRUE);
}

/* ------------------------------------------------------------------------ */
/* Infobox only                                                             */
/* ------------------------------------------------------------------------ */

typedef struct
{
	ApiJob             *job;
	LrsSearchResponse  *response;
	GPtrArray          *slots;     /* LrsInfobox or NULL, provider order */
	guint               pending;
} InfoboxRun;

static void
infobox_run_complete(
	InfoboxRun  *run
){
	g_autoptr(JsonNode) node = NULL;
	guint i;

	for (i = 0; i < run->slots->len; i++) {
		LrsInfobox *box = g_ptr_array_index(run->slots, i);

		if (box != NULL)
			g_ptr_array_add(run->response->infoboxes, lrs_infobox_ref(box));
	}
	node = lrs_search_response_to_json(run->response, NULL);
	finish_json(run->job, node);
	api_job_free(run->job);
	lrs_search_response_unref(run->response);
	g_ptr_array_unref(run->slots);
	g_free(run);
}

typedef struct
{
	InfoboxRun  *run;
	guint        slot;
} InfoboxSlot;

static void
on_infobox(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	InfoboxSlot *slot = user_data;
	InfoboxRun *run = slot->run;
	LrsInfobox *box;

	box = lrs_infobox_provider_fetch_finish(LRS_INFOBOX_PROVIDER(source), result, NULL);
	if (box != NULL)
		g_ptr_array_index(run->slots, slot->slot) = box;
	g_free(slot);
	if (--run->pending == 0)
		infobox_run_complete(run);
}

static void
null_safe_infobox_unref(
	gpointer  data
){
	if (data != NULL)
		lrs_infobox_unref(data);
}

static HtmxResponse *
handle_infobox(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	g_autoptr(WebPrefs) prefs = web_prefs_from_request(app, request);
	g_autoptr(LrsQuery) query = NULL;
	g_autoptr(GError) error = NULL;
	HtmxResponse *bad = NULL;
	GPtrArray *providers;
	InfoboxRun *run;
	guint i;

	(void)params;
	query = web_query_from_request(app, request, prefs, FALSE, &error);
	if (query == NULL)
		return web_json_error(400, "invalid_argument", error->message);

	run = g_new0(InfoboxRun, 1);
	run->job = api_job_new(app, request);
	if (!parse_output_params(request, run->job, &bad)) {
		api_job_free(run->job);
		g_free(run);
		return bad;
	}
	run->response = lrs_search_response_new(query);
	run->slots = g_ptr_array_new_with_free_func(null_safe_infobox_unref);
	run->pending = 1; /* guard until every provider has started */
	soup_server_message_pause(run->job->message);

	providers = lrs_context_get_infobox_providers(app->context);
	for (i = 0; i < providers->len; i++) {
		LrsInfoboxProvider *provider = g_ptr_array_index(providers, i);
		InfoboxSlot *slot;

		if (!lrs_infobox_provider_matches(provider, query))
			continue;
		slot = g_new0(InfoboxSlot, 1);
		slot->run = run;
		slot->slot = run->slots->len;
		g_ptr_array_add(run->slots, NULL);
		run->pending++;
		lrs_infobox_provider_fetch_async(provider, lrs_context_get_http_client(app->context),
		                                 lrs_context_get_cache(app->context), query, NULL,
		                                 on_infobox, slot);
	}
	if (--run->pending == 0)
		infobox_run_complete(run);
	return htmx_response_new_streaming();
}

/* ------------------------------------------------------------------------ */
/* Fetch                                                                    */
/* ------------------------------------------------------------------------ */

static void
on_fetch_done(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	ApiJob *job = user_data;
	g_autoptr(LrsExtractResult) page = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) node = NULL;

	page = lrs_context_fetch_finish(LRS_CONTEXT(source), result, &error);
	if (page == NULL) {
		finish_error(job, error);
		api_job_free(job);
		return;
	}
	if (job->max_chars > 0 && page->length > job->max_chars) {
		gchar *cut = g_utf8_substring(page->text, 0, job->max_chars);

		g_free(page->text);
		page->text = cut;
		page->length = job->max_chars;
		page->truncated = TRUE;
	}
	node = lrs_extract_result_to_json(page);
	finish_json(job, node);
	api_job_free(job);
}

static HtmxResponse *
handle_fetch(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	const gchar *url = htmx_request_get_query_param(request, "url");
	const gchar *max = htmx_request_get_query_param(request, "max_chars");
	const gchar *archive = htmx_request_get_query_param(request, "archive");
	LrsFetchArchive mode = LRS_FETCH_ARCHIVE_NEVER;
	g_autoptr(GError) error = NULL;
	HtmxResponse *bad = NULL;
	ApiJob *job;
	guint64 n = 0;

	(void)params;
	if (!lrs_safe_fetch_check_url(url, &error))
		return web_json_error(web_status_for_error(error),
		                      lrs_error_code_to_string(error->code), error->message);
	if (max != NULL && max[0] != '\0' &&
	    !g_ascii_string_to_unsigned(max, 10, 100, 1000000, &n, NULL))
		return web_json_error(400, "invalid_argument", "max_chars must be between 100 and 1000000");
	if (archive != NULL && archive[0] != '\0' && !lrs_fetch_archive_from_string(archive, &mode))
		return web_json_error(400, "invalid_argument", "archive must be never, fallback or only");
	job = api_job_new(app, request);
	job->max_chars = (glong)n;
	if (!parse_output_params(request, job, &bad)) {
		api_job_free(job);
		return bad;
	}
	soup_server_message_pause(job->message);
	lrs_context_fetch_archive_async(app->context, url, mode, NULL, on_fetch_done, job);
	return htmx_response_new_streaming();
}

/* ------------------------------------------------------------------------ */
/* Autocomplete                                                             */
/* ------------------------------------------------------------------------ */

static void
on_autocomplete(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	ApiJob *job = user_data;
	g_autoptr(GPtrArray) items = NULL;
	g_autoptr(JsonBuilder) b = json_builder_new();
	g_autoptr(JsonNode) node = NULL;
	const gchar *q = g_object_get_data(G_OBJECT(job->message), "lrs-q");
	guint i;

	items = lrs_context_autocomplete_finish(LRS_CONTEXT(source), result, NULL);
	/* OpenSearch suggestions format: [query, [completions...]] */
	json_builder_begin_array(b);
	json_builder_add_string_value(b, q != NULL ? q : "");
	json_builder_begin_array(b);
	for (i = 0; items != NULL && i < items->len; i++)
		json_builder_add_string_value(b, g_ptr_array_index(items, i));
	json_builder_end_array(b);
	json_builder_end_array(b);
	node = json_builder_get_root(b);
	finish_json(job, node);
	api_job_free(job);
}

static HtmxResponse *
handle_autocomplete(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	const gchar *q = htmx_request_get_query_param(request, "q");
	ApiJob *job;

	(void)params;
	job = api_job_new(app, request);
	g_object_set_data_full(G_OBJECT(job->message), "lrs-q", g_strdup(q != NULL ? q : ""), g_free);
	soup_server_message_pause(job->message);
	lrs_context_autocomplete_async(app->context, q, NULL, on_autocomplete, job);
	return htmx_response_new_streaming();
}

/* ------------------------------------------------------------------------ */
/* Introspection                                                            */
/* ------------------------------------------------------------------------ */

static HtmxResponse *
handle_engines(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	g_autoptr(GPtrArray) engines = lrs_context_list_engines(app->context);
	g_autoptr(JsonNode) node = lrs_engines_to_json(engines, NULL);

	(void)request;
	(void)params;
	return web_json_response(node, 200);
}

static HtmxResponse *
handle_stats(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	g_autoptr(GPtrArray) engines = lrs_context_list_engines(app->context);
	g_autoptr(JsonNode) node = lrs_engines_to_json(engines, lrs_context_get_health(app->context));
	JsonObject *root = json_node_get_object(node);

	(void)request;
	(void)params;
	json_object_set_string_member(root, "schema", "libresearch.stats/1");
	json_object_set_int_member(root, "uptime_s", (g_get_monotonic_time() - app->started) / G_USEC_PER_SEC);
	json_object_set_string_member(root, "version", LRS_VERSION);
	return web_json_response(node, 200);
}

static HtmxResponse *
handle_bangs(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	g_autoptr(GPtrArray) bangs = lrs_bang_table_list(lrs_context_get_bangs(app->context));
	g_autoptr(JsonNode) node = lrs_bangs_to_json(bangs);

	(void)request;
	(void)params;
	return web_json_response(node, 200);
}

static HtmxResponse *
handle_modules(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	LrsModuleManager *manager = lrs_context_get_modules(app->context);
	g_autoptr(GPtrArray) modules = lrs_module_manager_list(manager);
	const gchar * const *errors = lrs_module_manager_get_errors(manager);
	g_autoptr(JsonBuilder) b = json_builder_new();
	g_autoptr(JsonNode) node = NULL;
	guint i;

	(void)request;
	(void)params;
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "schema");
	json_builder_add_string_value(b, "libresearch.modules/1");
	json_builder_set_member_name(b, "modules");
	json_builder_begin_array(b);
	for (i = 0; i < modules->len; i++) {
		LrsModule *m = g_ptr_array_index(modules, i);

		json_builder_begin_object(b);
		json_builder_set_member_name(b, "name");
		json_builder_add_string_value(b, lrs_module_get_name(m));
		json_builder_set_member_name(b, "description");
		json_builder_add_string_value(b, lrs_module_get_description(m) != NULL ?
		                              lrs_module_get_description(m) : "");
		json_builder_set_member_name(b, "version");
		json_builder_add_string_value(b, lrs_module_get_version(m) != NULL ?
		                              lrs_module_get_version(m) : "");
		json_builder_set_member_name(b, "priority");
		json_builder_add_int_value(b, lrs_module_get_priority(m));
		json_builder_set_member_name(b, "active");
		json_builder_add_boolean_value(b, lrs_module_is_active(m));
		json_builder_end_object(b);
	}
	json_builder_end_array(b);
	json_builder_set_member_name(b, "errors");
	json_builder_begin_array(b);
	for (i = 0; errors[i] != NULL; i++)
		json_builder_add_string_value(b, errors[i]);
	json_builder_end_array(b);
	json_builder_end_object(b);
	node = json_builder_get_root(b);
	return web_json_response(node, 200);
}

/* Always behind a token (enforced by the auth middleware). */
static HtmxResponse *
handle_config(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	g_autofree gchar *dump = lrs_config_dump(web_app_config(app), TRUE);
	HtmxResponse *response = htmx_response_new_with_content(dump);

	(void)request;
	(void)params;
	htmx_response_set_content_type(response, "application/yaml; charset=utf-8");
	htmx_response_add_header(response, "Cache-Control", "no-store");
	return response;
}

static HtmxResponse *
handle_openapi(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	g_autoptr(GBytes) data = g_resources_lookup_data("/org/libresearch/web/openapi.yaml", 0, NULL);
	HtmxResponse *response;

	(void)request;
	(void)params;
	(void)user_data;
	if (data == NULL)
		return htmx_response_not_found();
	response = htmx_response_new();
	htmx_response_set_bytes(response, data);
	htmx_response_set_content_type(response, "application/yaml; charset=utf-8");
	return response;
}

static HtmxResponse *
handle_healthz(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	g_autoptr(JsonBuilder) b = json_builder_new();
	g_autoptr(JsonNode) node = NULL;

	(void)request;
	(void)params;
	(void)user_data;
	/* intentionally minimal: no counts, no configuration */
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "status");
	json_builder_add_string_value(b, "ok");
	json_builder_set_member_name(b, "version");
	json_builder_add_string_value(b, LRS_VERSION);
	json_builder_end_object(b);
	node = json_builder_get_root(b);
	return web_json_response(node, 200);
}

static HtmxResponse *
handle_api_not_found(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	(void)request;
	(void)params;
	(void)user_data;
	return web_json_error(404, "not_found", "no such API endpoint (see /api/v1/openapi.yaml)");
}

/**
 * web_api_register:
 * @app: the application
 * @router: the router
 *
 * Registers /api/v1/... and /healthz.
 */
void
web_api_register(
	WebApp      *app,
	HtmxRouter  *router
){
	htmx_router_get(router, "/healthz", handle_healthz, app);
	htmx_router_get(router, "/api/v1/search", handle_search, app);
	htmx_router_get(router, "/api/v1/infobox", handle_infobox, app);
	htmx_router_get(router, "/api/v1/fetch", handle_fetch, app);
	htmx_router_get(router, "/api/v1/autocomplete", handle_autocomplete, app);
	htmx_router_get(router, "/api/v1/engines", handle_engines, app);
	htmx_router_get(router, "/api/v1/stats", handle_stats, app);
	htmx_router_get(router, "/api/v1/bangs", handle_bangs, app);
	htmx_router_get(router, "/api/v1/modules", handle_modules, app);
	htmx_router_get(router, "/api/v1/config", handle_config, app);
	htmx_router_get(router, "/api/v1/openapi.yaml", handle_openapi, app);
	htmx_router_get(router, "/api/v1/:unknown", handle_api_not_found, app);
}
