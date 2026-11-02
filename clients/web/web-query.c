/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* web-query.c - LQL over HTTP: /api/v1/query and the /query page */

#include "web-app.h"

#include <string.h>

/*
 * Both routes take the query in ?q= and normalise it with
 * lrs_lql_normalize(): a query that starts with a source runs as written,
 * "lql:" and the pipe shorthand ("gtk docs | filter site(...)") work too.
 * The other search parameters (category, engines, page, limit, lang,
 * safesearch, time_range, nocache) and the visitor's preferences become the defaults
 * of every search the query runs.
 *
 *   /api/v1/query  ?q= &explain=1 &format=json|jsonl|yaml|csv|plain
 *                  &fields=a,b   -> the "libresearch.query/1" document
 *   /query         an editor, the plan or the rows: result cards while the
 *                  rows still have url and title, a table otherwise
 *
 * The search box sends LQL here: /search redirects to /query when
 * lrs_lql_detect() recognises its text. Both routes are rate limited by
 * rate_limit.query_per_minute (web-app.c).
 */

#define EXAMPLE_QUERY "search \"gtk4 list view\" | filter site(\"docs.gtk.org\") or site(\"blogs.gnome.org\") | fields url, title, snippet, published"

typedef struct
{
	WebApp             *app;
	SoupServerMessage  *message;
	WebPrefs           *prefs;     /* the page only */
	gchar              *text;      /* the normalised query */
	gchar              *typed;     /* what was typed, for the editor */
	gboolean            explain;
	LrsOutputFormat     format;
	gchar             **fields;
} QueryJob;

static void
query_job_free(
	QueryJob  *job
){
	g_object_unref(job->message);
	g_clear_pointer(&job->prefs, web_prefs_free);
	g_free(job->text);
	g_free(job->typed);
	g_strfreev(job->fields);
	g_free(job);
}

static gboolean
param_true(
	HtmxRequest  *request,
	const gchar  *name
){
	const gchar *v = htmx_request_get_query_param(request, name);

	return g_strcmp0(v, "1") == 0 || g_strcmp0(v, "true") == 0 || g_strcmp0(v, "on") == 0;
}

/* An LQL error as the API's error document, with the position and a
 * caret excerpt; other errors as usual. */
static void
finish_api_error(
	QueryJob      *job,
	const GError  *error
){
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *text = NULL;
	guint status;

	if (error->domain == LQL_ERROR) {
		g_autoptr(JsonBuilder) b = json_builder_new();
		g_autofree gchar *formatted = lql_error_format(job->text, error);
		guint line = 0;
		guint column = 0;
		gboolean located = lql_error_get_position(error, &line, &column);

		status = error->code == LQL_ERROR_SOURCE ? 502 : error->code == LQL_ERROR_LIMIT ? 422 : 400;
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "error");
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "code");
		json_builder_add_string_value(b, error->code == LQL_ERROR_SOURCE ? "search_failed" : "invalid_query");
		json_builder_set_member_name(b, "message");
		json_builder_add_string_value(b, error->message);
		json_builder_set_member_name(b, "detail");
		json_builder_add_string_value(b, formatted);
		json_builder_set_member_name(b, "line");
		if (located)
			json_builder_add_int_value(b, line);
		else
			json_builder_add_null_value(b);
		json_builder_set_member_name(b, "column");
		if (located)
			json_builder_add_int_value(b, column);
		else
			json_builder_add_null_value(b);
		json_builder_end_object(b);
		json_builder_end_object(b);
		node = json_builder_get_root(b);
	} else {
		status = web_status_for_error(error);
		node = lrs_error_to_json(error);
	}
	text = lrs_json_to_string(node, FALSE);
	web_finish_message(job->message, status, "application/json; charset=utf-8", text, strlen(text));
}

/* ------------------------------------------------------------------------ */
/* /api/v1/query                                                            */
/* ------------------------------------------------------------------------ */

static const gchar *
content_type_for(
	LrsOutputFormat  format
){
	switch (format) {
	case LRS_OUTPUT_FORMAT_YAML:  return "application/yaml; charset=utf-8";
	case LRS_OUTPUT_FORMAT_CSV:   return "text/csv; charset=utf-8";
	case LRS_OUTPUT_FORMAT_JSONL: return "application/jsonl; charset=utf-8";
	case LRS_OUTPUT_FORMAT_PLAIN: return "text/plain; charset=utf-8";
	case LRS_OUTPUT_FORMAT_JSON:
	default:                      return "application/json; charset=utf-8";
	}
}

static void
on_api_query_done(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	QueryJob *job = user_data;
	g_autoptr(LrsLqlResult) out = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;

	out = lrs_lql_run_finish(LRS_CONTEXT(source), result, &error);
	if (out != NULL)
		text = lrs_serialize_table(out, job->text, job->format, (const gchar * const *)job->fields, &error);
	if (text == NULL)
		finish_api_error(job, error);
	else
		web_finish_message(job->message, 200, content_type_for(job->format), text, strlen(text));
	query_job_free(job);
}

/* Disabled LQL, a missing q or bad options: an error response, or NULL. */
static HtmxResponse *
check_request(
	WebApp       *app,
	HtmxRequest  *request,
	gboolean      api
){
	const gchar *q = htmx_request_get_query_param(request, "q");

	if (!lrs_config_get_bool(web_app_config(app), "lql.enabled"))
		return web_json_error(403, "forbidden", "LQL is disabled on this server (lql.enabled)");
	if (api && (q == NULL || q[strspn(q, " \t\r\n")] == '\0'))
		return web_json_error(400, "invalid_argument", "missing query parameter 'q'");
	return NULL;
}

/* The defaults every search of the query starts from: the request's search
 * parameters over the visitor's preferences. */
static LrsQuery *
base_query(
	WebApp       *app,
	HtmxRequest  *request,
	WebPrefs     *prefs,
	GError      **error
){
	return web_query_from_request(app, request, prefs, FALSE, error);
}

static HtmxResponse *
handle_api_query(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	const gchar *format = htmx_request_get_query_param(request, "format");
	const gchar *fields = htmx_request_get_query_param(request, "fields");
	g_autoptr(WebPrefs) prefs = NULL;
	g_autoptr(LrsQuery) base = NULL;
	g_autoptr(LrsLens) lens = NULL;
	g_autoptr(GError) error = NULL;
	HtmxResponse *bad;
	QueryJob *job;

	(void)params;
	if ((bad = check_request(app, request, TRUE)) != NULL)
		return bad;
	prefs = web_prefs_from_request(app, request);
	base = base_query(app, request, prefs, &error);
	if (base == NULL)
		return web_json_error(400, "invalid_argument", error->message);

	job = g_new0(QueryJob, 1);
	job->app = app;
	job->message = g_object_ref(htmx_request_get_message(request));
	job->format = LRS_OUTPUT_FORMAT_JSON;
	job->explain = param_true(request, "explain");
	job->text = lrs_lql_normalize(lrs_context_get_lql_environment(app->context),
	                              htmx_request_get_query_param(request, "q"));
	if (format != NULL && format[0] != '\0' &&
	    (!lrs_output_format_from_string(format, &job->format) || job->format == LRS_OUTPUT_FORMAT_RSS)) {
		query_job_free(job);
		return web_json_error(400, "invalid_argument", "format must be json, jsonl, yaml, csv or plain");
	}
	if (fields != NULL && fields[0] != '\0') {
		guint i;

		job->fields = g_strsplit(fields, ",", -1);
		for (i = 0; job->fields[i] != NULL; i++)
			g_strstrip(job->fields[i]);
	}
	lens = web_lens_for(app, prefs);
	soup_server_message_pause(job->message);
	lrs_lql_run_async(app->context, job->text, base, lens, job->explain, NULL, on_api_query_done, job);
	return htmx_response_new_streaming();
}

/* ------------------------------------------------------------------------ */
/* /query                                                                   */
/* ------------------------------------------------------------------------ */

static void
render_editor(
	GString      *out,
	const gchar  *typed,
	gboolean      explain
){
	g_autofree gchar *escaped = web_escape(typed != NULL ? typed : "");
	g_autofree gchar *example = web_escape(EXAMPLE_QUERY);

	g_string_append_printf(out,
		"<form class=\"lql-editor\" action=\"/query\" method=\"get\">"
		"<label for=\"lql-q\">LQL query</label>"
		"<textarea id=\"lql-q\" name=\"q\" rows=\"4\" spellcheck=\"false\" autocomplete=\"off\" "
		"placeholder=\"%s\">%s</textarea>"
		"<div class=\"lql-actions\">"
		"<button type=\"submit\">Run</button>"
		"<label><input type=\"checkbox\" name=\"explain\" value=\"1\"%s> Explain the plan instead</label>"
		"<a href=\"/help#lql\">LQL help</a>"
		"</div></form>\n",
		example, escaped, explain ? " checked" : "");
}

/* One cell's text: Timestamps as ISO 8601, Arrays joined, NULL empty. */
static gchar *
cell_text(
	LqlValue  *value
){
	if (value == NULL || lql_value_is_null(value))
		return g_strdup("");
	if (lql_value_get_value_type(value) == LQL_VALUE_TYPE_TIMESTAMP)
		return lql_timestamp_format_iso8601(lql_value_get_timestamp(value));
	if (lql_value_get_value_type(value) == LQL_VALUE_TYPE_ARRAY) {
		GPtrArray *items = lql_value_get_array(value);
		GString *text = g_string_new(NULL);
		guint i;

		for (i = 0; i < items->len; i++) {
			g_autofree gchar *item = cell_text(g_ptr_array_index(items, i));

			g_string_append_printf(text, "%s%s", i > 0 ? ", " : "", item);
		}
		return g_string_free(text, FALSE);
	}
	return lql_value_to_string(value);
}

static const gchar *
row_string(
	LqlRecord    *row,
	const gchar  *name
){
	LqlValue *value = lql_record_get(row, name);

	return value != NULL && lql_value_get_value_type(value) == LQL_VALUE_TYPE_STRING
		? lql_value_get_string(value) : NULL;
}

/* Rows that are still results: a card each, the other columns as chips. */
static void
render_cards(
	GString     *out,
	LqlTable    *table,
	WebPrefs    *prefs
){
	static const gchar * const card_columns[] = { "url", "title", "snippet", "host", "url_path", "thumbnail", NULL };
	const gchar *target = prefs->new_tab ? " target=\"_blank\"" : "";
	guint i;
	guint j;

	for (i = 0; i < lql_table_get_n_rows(table); i++) {
		LqlRecord *row = lql_table_get_row(table, i);
		g_autofree gchar *url = web_safe_url(row_string(row, "url"));
		g_autofree gchar *title = web_escape(row_string(row, "title") != NULL ? row_string(row, "title") :
		                                     row_string(row, "url"));
		g_autofree gchar *host_raw = lrs_url_get_host(row_string(row, "url"));
		g_autofree gchar *host = web_escape(host_raw);

		g_string_append(out, "<article class=\"result\">");
		g_string_append_printf(out, "<div class=\"crumb\"><span class=\"site\">%s</span></div>", host);
		g_string_append_printf(out, "<h3><a href=\"%s\" rel=\"noreferrer\"%s>%s</a></h3>", url, target, title);
		if (row_string(row, "snippet") != NULL) {
			g_autofree gchar *snippet = web_escape(row_string(row, "snippet"));

			g_string_append_printf(out, "<p>%s</p>", snippet);
		}
		g_string_append(out, "<div class=\"facts lql-chips\">");
		for (j = 0; j < lql_table_get_n_columns(table); j++) {
			const gchar *name = lql_column_get_name(lql_table_get_column(table, j));
			g_autofree gchar *raw = NULL;
			g_autofree gchar *text = NULL;
			g_autofree gchar *escaped_name = NULL;

			if (g_strv_contains(card_columns, name))
				continue;
			raw = cell_text(lql_record_get(row, name));
			if (raw[0] == '\0')
				continue;
			text = web_escape(raw);
			escaped_name = web_escape(name);
			g_string_append_printf(out, "<span><b>%s</b> %s</span>", escaped_name, text);
		}
		g_string_append(out, "</div></article>\n");
	}
}

/* Any other table: a plain HTML table with the column types in the head. */
static void
render_table(
	GString   *out,
	LqlTable  *table
){
	guint i;
	guint j;

	g_string_append(out, "<div class=\"lql-scroll\"><table class=\"lql-table\"><thead><tr>");
	for (j = 0; j < lql_table_get_n_columns(table); j++) {
		LqlColumn *column = lql_table_get_column(table, j);
		g_autofree gchar *name = web_escape(lql_column_get_name(column));

		g_string_append_printf(out, "<th title=\"%s\">%s</th>",
		                       lql_value_type_to_string(lql_column_get_column_type(column)), name);
	}
	g_string_append(out, "</tr></thead><tbody>");
	for (i = 0; i < lql_table_get_n_rows(table); i++) {
		LqlRecord *row = lql_table_get_row(table, i);

		g_string_append(out, "<tr>");
		for (j = 0; j < lql_table_get_n_columns(table); j++) {
			const gchar *name = lql_column_get_name(lql_table_get_column(table, j));
			LqlValue *value = lql_record_get(row, name);
			g_autofree gchar *raw = cell_text(value);
			g_autofree gchar *text = web_escape(raw);
			gboolean numeric = value != NULL && (lql_value_get_value_type(value) == LQL_VALUE_TYPE_INT ||
			                                     lql_value_get_value_type(value) == LQL_VALUE_TYPE_DOUBLE);

			if (strcmp(name, "url") == 0 && lrs_url_is_http(raw)) {
				g_autofree gchar *href = web_safe_url(raw);

				g_string_append_printf(out, "<td><a href=\"%s\" rel=\"noreferrer\">%s</a></td>", href, text);
			} else {
				g_string_append_printf(out, "<td%s>%s</td>", numeric ? " class=\"num\"" : "", text);
			}
		}
		g_string_append(out, "</tr>");
	}
	g_string_append(out, "</tbody></table></div>\n");
}

/* Engines that failed in any search of the query. */
static void
render_statuses(
	GString       *out,
	LrsLqlResult  *result
){
	g_autoptr(GPtrArray) statuses = lrs_lql_result_collect_statuses(result);
	guint i;

	if (statuses->len == 0)
		return;
	g_string_append(out, "<section class=\"infobox lql-engines\"><h2>Engines</h2><ul>");
	for (i = 0; i < statuses->len; i++) {
		LrsEngineStatus *status = g_ptr_array_index(statuses, i);
		g_autofree gchar *id = web_escape(status->engine_id);
		g_autofree gchar *message = web_escape(status->message != NULL ? status->message : "");

		g_string_append_printf(out, "<li class=\"state-%s\"><b>%s</b> %s %s</li>",
		                       lrs_engine_state_to_string(status->state), id,
		                       lrs_engine_state_to_string(status->state), message);
	}
	g_string_append(out, "</ul></section>");
}

static gchar *
render_query_page(
	QueryJob      *job,
	LrsLqlResult  *result,
	const GError  *error
){
	GString *out = g_string_new(NULL);

	web_page_open(out, job->app, job->prefs, job->typed != NULL && job->typed[0] != '\0' ? job->typed : "Query");
	web_page_topbar(out, job->prefs, NULL, job->prefs->category);
	g_string_append(out, "<main class=\"page lql-page\"><section class=\"results\">");
	render_editor(out, job->typed, job->explain);

	if (error != NULL) {
		g_autofree gchar *formatted = error->domain == LQL_ERROR ? lql_error_format(job->text, error)
		                                                        : g_strdup(error->message);
		g_autofree gchar *escaped = web_escape(formatted);

		g_string_append_printf(out, "<div class=\"notice error\"><strong>The query failed</strong>"
		                       "<pre class=\"lql-error\">%s</pre></div>", escaped);
	} else if (result != NULL && result->explain != NULL) {
		g_autofree gchar *escaped = web_escape(result->explain);

		g_string_append_printf(out, "<h2 class=\"lql-heading\">Plan</h2><pre class=\"lql-explain\">%s</pre>", escaped);
	} else if (result != NULL) {
		LqlTable *table = result->table;
		guint n = lql_table_get_n_rows(table);

		g_string_append_printf(out, "<p class=\"meta\"><span><strong>%u</strong> row%s</span>"
		                       "<span>%" G_GINT64_FORMAT " ms</span>%s</p>",
		                       n, n == 1 ? "" : "s", result->elapsed_ms,
		                       result->confidential ? "<span>confidential</span>" : "");
		if (n == 0)
			g_string_append(out, "<div class=\"notice\">No rows.</div>");
		else if (lql_table_has_column(table, "url") && lql_table_has_column(table, "title"))
			render_cards(out, table, job->prefs);
		else
			render_table(out, table);
	}
	g_string_append(out, "</section><aside>");
	if (result != NULL)
		render_statuses(out, result);
	g_string_append(out, "<section class=\"infobox lql-cheats\"><h2>LQL</h2><ul>"
	                     "<li><code>search \"text\", category: CODE</code></li>"
	                     "<li><code>filter site(\"x.org\") and not filetype(\"pdf\")</code></li>"
	                     "<li><code>filter published &gt;= now() - 7d</code></li>"
	                     "<li><code>filter extra.stars &gt; 100</code></li>"
	                     "<li><code>summarize count(), by: {host}</code></li>"
	                     "<li><code>sort score DESC | limit 10</code></li>"
	                     "<li><code>gtk docs | filter intitle(\"list\")</code> in the search box</li>"
	                     "</ul></section>");
	g_string_append(out, "</aside></main>\n");
	web_page_close(out);
	return g_string_free(out, FALSE);
}

static void
on_page_query_done(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	QueryJob *job = user_data;
	g_autoptr(LrsLqlResult) out = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *html = NULL;
	guint status = 200;

	out = lrs_lql_run_finish(LRS_CONTEXT(source), result, &error);
	if (out == NULL)
		status = error->domain == LQL_ERROR ? (error->code == LQL_ERROR_SOURCE ? 502 : 400) : web_status_for_error(error);
	html = render_query_page(job, out, error);
	web_finish_message(job->message, status, "text/html; charset=utf-8", html, strlen(html));
	query_job_free(job);
}

static HtmxResponse *
handle_query_page(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	const gchar *q = htmx_request_get_query_param(request, "q");
	g_autoptr(LrsQuery) base = NULL;
	g_autoptr(LrsLens) lens = NULL;
	g_autoptr(GError) error = NULL;
	QueryJob *job;

	(void)params;
	job = g_new0(QueryJob, 1);
	job->app = app;
	job->message = g_object_ref(htmx_request_get_message(request));
	job->prefs = web_prefs_from_request(app, request);
	job->typed = g_strdup(q != NULL ? q : "");
	job->explain = param_true(request, "explain");

	/* no query (or LQL disabled): the editor alone */
	if (!lrs_config_get_bool(web_app_config(app), "lql.enabled")) {
		g_autofree gchar *html = web_render_error_page(app, job->prefs, "LQL is disabled",
		                                               "This server does not accept LQL queries (lql.enabled).");
		g_autoptr(GString) out = g_string_new(html);

		query_job_free(job);
		return web_html_response(out, 403);
	}
	if (q == NULL || q[strspn(q, " \t\r\n")] == '\0') {
		g_autofree gchar *html = render_query_page(job, NULL, NULL);
		g_autoptr(GString) out = g_string_new(html);

		query_job_free(job);
		return web_html_response(out, 200);
	}

	job->text = lrs_lql_normalize(lrs_context_get_lql_environment(app->context), q);
	base = base_query(app, request, job->prefs, &error);
	if (base == NULL) {
		g_autofree gchar *html = render_query_page(job, NULL, error);
		g_autoptr(GString) out = g_string_new(html);

		query_job_free(job);
		return web_html_response(out, 400);
	}
	lens = web_lens_for(app, job->prefs);
	soup_server_message_pause(job->message);
	lrs_lql_run_async(app->context, job->text, base, lens, job->explain, NULL, on_page_query_done, job);
	return htmx_response_new_streaming();
}

/**
 * web_query_redirect:
 * @app: the application
 * @q: what was typed in the search box
 *
 * Returns: (transfer full) (nullable): a 303 to /query when @q is LQL
 *   (the "lql:" prefix or the pipe shorthand), %NULL for a plain search
 */
HtmxResponse *
web_query_redirect(
	WebApp       *app,
	const gchar  *q
){
	HtmxResponse *response;
	g_autofree gchar *escaped = NULL;
	g_autofree gchar *location = NULL;

	if (q == NULL || !lrs_config_get_bool(web_app_config(app), "lql.enabled") ||
	    !lrs_lql_detect(lrs_context_get_lql_environment(app->context), q, NULL))
		return NULL;
	escaped = g_uri_escape_string(q, NULL, FALSE);
	location = g_strdup_printf("/query?q=%s", escaped);
	response = htmx_response_new();
	htmx_response_set_status(response, 303);
	htmx_response_add_header(response, "Location", location);
	return response;
}

/**
 * web_query_register:
 * @app: the application
 * @router: the router
 *
 * Adds /api/v1/query and /query.
 */
void
web_query_register(
	WebApp      *app,
	HtmxRouter  *router
){
	htmx_router_get(router, "/api/v1/query", handle_api_query, app);
	htmx_router_get(router, "/query", handle_query_page, app);
}
