/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* web-query.c - LQL over HTTP: /api/v1/query and the /query page */

#include "web-app.h"
#include "chart/lql-chart-svg.h"

#include <string.h>

/*
 * Both routes take the query in ?q= and normalise it with
 * lrs_lql_normalize(): a query that starts with a source runs as written,
 * "lql:" and the pipe shorthand ("gtk docs | filter site(...)") work too.
 * The other search parameters (category, engines, page, limit, lang,
 * safesearch, time_range, nocache) and the visitor's preferences become the defaults
 * of every search the query runs.
 *
 *   /api/v1/query  ?q= &explain=1 &format=json|jsonl|yaml|csv|rss|plain
 *                  &fields=a,b   -> the "libresearch.query/1" document
 *   /query         an editor, the plan or the rows: result cards while the
 *                  rows still have url and title, a table otherwise;
 *                  &preview=N (or 1/on: PREVIEW_DEFAULT) folds table cells
 *                  longer than N characters, or with several lines, behind
 *                  a disclosure arrow that opens the whole text
 *
 * The search box sends LQL here: /search redirects to /query when
 * lrs_lql_detect() recognises its text. Both routes are rate limited by
 * rate_limit.query_per_minute (web-app.c).
 */

/* characters shown before a folded cell's arrow when ?preview=1 */
#define PREVIEW_DEFAULT (80)
/* the longest preview ?preview=N may ask for */
#define PREVIEW_MAX (10000)

#define EXAMPLE_QUERY "search \"gtk4 list view\" | filter site(\"docs.gtk.org\") or site(\"blogs.gnome.org\") | fields url, title, snippet, published"

typedef struct
{
	WebApp             *app;
	SoupServerMessage  *message;
	WebPrefs           *prefs;     /* the page only */
	gchar              *text;      /* the normalised query */
	gchar              *typed;     /* what was typed, for the editor */
	gboolean            explain;
	guint               preview;   /* the page only: 0 shows cells whole */
	LrsOutputFormat     format;
	gchar             **fields;
	gchar              *self_url;  /* the API: the RSS channel's link */
} QueryJob;

static void
query_job_free(
	QueryJob  *job
){
	g_object_unref(job->message);
	g_clear_pointer(&job->prefs, web_prefs_free);
	g_free(job->text);
	g_free(job->typed);
	g_free(job->self_url);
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

/*
 * query_preview:
 * @request: the /query request
 *
 * Reads ?preview=: "1", "true" or "on" mean PREVIEW_DEFAULT characters, a
 * number from 1 to PREVIEW_MAX is the length itself, and anything else
 * (absent, "0", junk) turns folding off.
 *
 * Returns: the preview length, 0 when cells are shown whole
 */
static guint
query_preview(
	HtmxRequest  *request
){
	const gchar *v = htmx_request_get_query_param(request, "preview");
	guint64 n;

	if (v == NULL)
		return 0;
	if (param_true(request, "preview"))
		return PREVIEW_DEFAULT;
	if (!g_ascii_string_to_unsigned(v, 10, 0, PREVIEW_MAX, &n, NULL))
		return 0;
	return (guint)n;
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
	case LRS_OUTPUT_FORMAT_RSS:   return "application/rss+xml; charset=utf-8";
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
	if (out != NULL && job->format == LRS_OUTPUT_FORMAT_RSS && job->fields == NULL) {
		/* a feed of the query, its channel linking to the /query page */
		g_autofree gchar *title = g_strdup_printf("libresearch: %s", job->text);

		text = lrs_lql_result_to_rss(out, title, job->self_url, NULL, NULL);
	} else if (out != NULL) {
		text = lrs_serialize_table(out, job->text, job->format, (const gchar * const *)job->fields, &error);
	}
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
	if (format != NULL && format[0] != '\0' && !lrs_output_format_from_string(format, &job->format)) {
		query_job_free(job);
		return web_json_error(400, "invalid_argument", "format must be json, jsonl, yaml, csv, rss or plain");
	}
	if (job->format == LRS_OUTPUT_FORMAT_RSS) {
		g_autofree gchar *base_url = web_base_url(app, request);
		g_autofree gchar *escaped = g_uri_escape_string(htmx_request_get_query_param(request, "q"), NULL, FALSE);

		job->self_url = g_strdup_printf("%s/query?q=%s", base_url, escaped);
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
	WebApp       *app,
	const gchar  *typed,
	gboolean      explain,
	guint         preview
){
	g_autofree gchar *escaped = web_escape(typed != NULL ? typed : "");
	g_autofree gchar *example = web_escape(EXAMPLE_QUERY);
	g_autofree gchar *highlighted = web_lql_highlight_html(app, typed != NULL ? typed : "");

	/* the textarea works alone; app.js shows the highlighted overlay and
	 * the completion popup (Ctrl+Space), and fills the status line */
	g_string_append_printf(out,
		"<form class=\"lql-editor\" action=\"/query\" method=\"get\">"
		"<label for=\"lql-q\">LQL query</label>"
		"<div class=\"lql-input\">"
		"<textarea id=\"lql-q\" name=\"q\" rows=\"4\" spellcheck=\"false\" autocomplete=\"off\" "
		"placeholder=\"%s\">%s</textarea>"
		"<pre class=\"lql-code lql-overlay\" aria-hidden=\"true\">%s</pre></div>"
		"<div id=\"lql-status\" class=\"lql-status\" aria-live=\"polite\"></div>"
		"<div class=\"lql-actions\">"
		"<button type=\"submit\">Run</button>"
		"<label><input type=\"checkbox\" name=\"explain\" value=\"1\"%s> Explain the plan instead</label>"
		"<label title=\"Show the first %u characters of long or multi-line cells; the arrow opens the whole text\">"
		"<input type=\"checkbox\" name=\"preview\" value=\"%u\"%s> Fold long text</label>"
		"<span class=\"lql-keys\"><kbd>Enter</kbd> runs, <kbd>Shift</kbd>+<kbd>Enter</kbd> adds a line, "
		"<kbd>Ctrl</kbd>+<kbd>Space</kbd> completes</span>"
		"<a href=\"/help#lql\">LQL help</a>"
		"</div></form>\n",
		example, escaped, highlighted, explain ? " checked" : "",
		preview > 0 ? preview : PREVIEW_DEFAULT, preview > 0 ? preview : PREVIEW_DEFAULT,
		preview > 0 ? " checked" : "");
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

/*
 * cell_html:
 * @raw: the cell's text (cell_text())
 * @target: the anchor's target attribute, or ""
 * @preview: fold text longer than this many characters; 0 never folds
 *
 * A cell's HTML: a link() value ("[text](url)", http or https only) as an
 * anchor, anything else escaped. With @preview, text longer than @preview
 * characters or with a line break becomes a <details>: the summary (its
 * disclosure arrow, and the first @preview characters of the first line)
 * while closed, the whole text with its line breaks once opened. The
 * browser does the folding, so it works without JavaScript, and an opened
 * cell grows its row and column like any other content.
 *
 * Returns: (transfer full): the HTML
 */
static gchar *
cell_html(
	const gchar  *raw,
	const gchar  *target,
	guint         preview
){
	g_autofree gchar *text = NULL;
	g_autofree gchar *url = NULL;
	const gchar *newline;
	glong length;

	if (lql_link_parse(raw, &text, &url) && lrs_url_is_http(url)) {
		g_autofree gchar *href = web_safe_url(url);
		g_autofree gchar *shown = web_escape(text[0] != '\0' ? text : url);

		return g_strdup_printf("<a href=\"%s\" rel=\"noreferrer\"%s>%s</a>", href, target, shown);
	}

	/* short single-line text (or folding off): as it is */
	newline = strchr(raw, '\n');
	length = g_utf8_strlen(raw, -1);
	if (preview == 0 || (newline == NULL && length <= (glong)preview))
		return web_escape(raw);

	/* the head: the first line with text, cut to @preview characters */
	{
		const gchar *start = raw + strspn(raw, " \t\r\n");
		const gchar *end = strchr(start, '\n');
		glong first_line = end != NULL ? g_utf8_strlen(start, end - start) : g_utf8_strlen(start, -1);
		glong shown = MIN(first_line, (glong)preview);
		g_autofree gchar *head = g_utf8_substring(start, 0, shown);
		g_autofree gchar *head_html = web_escape(g_strchomp(head));
		g_autofree gchar *body_html = web_escape(raw);

		return g_strdup_printf("<details class=\"lql-fold\"><summary><span class=\"lql-fold-head\">%s…</span>"
		                       "</summary><div class=\"lql-fold-body\">%s</div></details>", head_html, body_html);
	}
}

/* ------------------------------------------------------------------------ */
/* page_content and charts                                                  */
/* ------------------------------------------------------------------------ */

/* Reader images through /proxy when the visitor wants that. */
static gchar *
query_image_url(
	const gchar  *url,
	gpointer      user_data
){
	WebPrefs *prefs = user_data;
	g_autofree gchar *encoded = NULL;

	if (!lrs_url_is_http(url))
		return NULL;
	if (!prefs->image_proxy)
		return g_strdup(url);
	encoded = g_uri_escape_string(url, NULL, FALSE);
	return g_strconcat("/proxy?url=", encoded, NULL);
}

/* Whether @value is a page_content record (its "schema" says so). */
static gboolean
is_page_record(
	LqlValue  *value
){
	LqlRecord *record;
	LqlValue *schema;

	if (value == NULL || lql_value_get_value_type(value) != LQL_VALUE_TYPE_RECORD)
		return FALSE;
	record = lql_value_get_record(value);
	schema = lql_record_get(record, "schema");
	return schema != NULL && lql_value_get_value_type(schema) == LQL_VALUE_TYPE_STRING &&
	       strcmp(lql_value_get_string(schema), LRS_READER_SCHEMA) == 0;
}

/* A page record folded: "Read it here" opens the reader's rendering. */
static void
render_page_record(
	GString    *out,
	LqlValue   *value,
	WebPrefs   *prefs
){
	g_autoptr(JsonNode) node = lrs_lql_value_to_json(value);
	g_autofree gchar *html = lrs_reader_render_html(node, query_image_url, prefs);
	JsonObject *o = json_node_get_object(node);
	g_autofree gchar *kind = web_escape(json_object_get_string_member_with_default(o, "kind", ""));
	g_autofree gchar *site = web_escape(json_object_get_string_member_with_default(o, "site", ""));

	g_string_append_printf(out, "<details class=\"reader-inline\"><summary>Read it here <small>%s · %s</small>"
	                       "</summary>%s</details>", kind, site, html);
}

/* The table's chart (the chart command), as inline SVG. Its <style> is
 * dropped: the page's CSP allows only the instance's own style sheets, and
 * main.css styles .lql-chart from the visitor's theme instead. */
static void
render_chart(
	GString   *out,
	LqlTable  *table
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *svg = NULL;
	gchar *style;
	gchar *end;

	if (lql_table_get_chart(table) == NULL)
		return;
	svg = lql_chart_render_svg(table, 760, 320, TRUE, NULL, &error);
	if (svg == NULL) {
		g_autofree gchar *message = web_escape(error->message);

		g_string_append_printf(out, "<div class=\"notice\">The chart could not be drawn: %s</div>", message);
		return;
	}
	while ((style = strstr(svg, "<style>")) != NULL && (end = strstr(style, "</style>")) != NULL)
		memmove(style, end + strlen("</style>"), strlen(end + strlen("</style>")) + 1);
	g_string_append_printf(out, "<figure class=\"lql-chart-figure\">%s</figure>\n", svg);
}

/* What failed without stopping the run (unread pages, ...). */
static void
render_warnings(
	GString       *out,
	LrsLqlResult  *result
){
	guint i;

	if (result->warnings == NULL || result->warnings->len == 0)
		return;
	g_string_append(out, "<div class=\"notice warning\"><strong>Warnings</strong><ul>");
	for (i = 0; i < result->warnings->len; i++) {
		g_autofree gchar *line = web_escape(g_ptr_array_index(result->warnings, i));

		g_string_append_printf(out, "<li>%s</li>", line);
	}
	g_string_append(out, "</ul></div>");
}

/* Rows that are still results: a card each, the other columns as chips. */
static void
render_cards(
	GString     *out,
	LqlTable    *table,
	WebPrefs    *prefs
){
	static const gchar * const card_columns[] = {
		"url", "title", "snippet", "host", "url_path", "thumbnail", LRS_LQL_PAGE_CONTENT, NULL
	};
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
		if (is_page_record(lql_record_get(row, LRS_LQL_PAGE_CONTENT)))
			render_page_record(out, lql_record_get(row, LRS_LQL_PAGE_CONTENT), prefs);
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
			text = cell_html(raw, target, 0);
			escaped_name = web_escape(name);
			g_string_append_printf(out, "<span><b>%s</b> %s</span>", escaped_name, text);
		}
		g_string_append(out, "</div></article>\n");
	}
}

/* Any other table: a plain HTML table with the column types in the head;
 * the url column and link() values are anchors, and with @preview long
 * cells fold (cell_html()). */
static void
render_table(
	GString   *out,
	LqlTable  *table,
	guint      preview,
	WebPrefs  *prefs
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
			g_autofree gchar *text = cell_html(raw, "", preview);
			gboolean numeric = value != NULL && (lql_value_get_value_type(value) == LQL_VALUE_TYPE_INT ||
			                                     lql_value_get_value_type(value) == LQL_VALUE_TYPE_DOUBLE);

			if (is_page_record(value)) {
				g_string_append(out, "<td class=\"reader-cell\">");
				render_page_record(out, value, prefs);
				g_string_append(out, "</td>");
			} else if (strcmp(name, "url") == 0 && lrs_url_is_http(raw)) {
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
	render_editor(out, job->app, job->typed, job->explain, job->preview);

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

		g_autofree gchar *save = NULL;

		/* a query that ran can be saved, and so becomes an RSS feed */
		if (web_saved_available(job->app)) {
			g_autofree gchar *escaped = g_uri_escape_string(job->text, NULL, FALSE);

			save = g_strdup_printf("<a class=\"lql-save\" href=\"/saved?q=%s#new\" "
			                       "title=\"Save this query and get an RSS feed of it\">Save</a>", escaped);
		}
		g_string_append_printf(out, "<p class=\"meta\"><span><strong>%u</strong> row%s</span>"
		                       "<span>%" G_GINT64_FORMAT " ms</span>%s%s</p>",
		                       n, n == 1 ? "" : "s", result->elapsed_ms,
		                       result->confidential ? "<span>confidential</span>" : "",
		                       save != NULL ? save : "");
		render_warnings(out, result);
		render_chart(out, table);
		if (n == 0)
			g_string_append(out, "<div class=\"notice\">No rows.</div>");
		else if (web_research_render_answer(out, table))
			; /* a research answer: the text with its sources */
		else if (lql_table_has_column(table, "url") && lql_table_has_column(table, "title"))
			render_cards(out, table, job->prefs);
		else
			render_table(out, table, job->preview, job->prefs);
	}
	g_string_append(out, "</section><aside>");
	if (result != NULL)
		render_statuses(out, result);
	{
		static const gchar * const cheats[] = {
			"search \"text\", category: CODE",
			"search \"x\" | filter site(\"x.org\") and not filetype(\"pdf\")",
			"search \"x\" | filter published >= now() - 7d",
			"search \"x\" | filter extra.stars > 100",
			"search \"x\" | summarize count(), by: {host}",
			"search \"x\" | sort score DESC | limit 10",
			"search \"beef stew recipe\" | filter is_not_null(page_content)",
			"read \"https://en.wikipedia.org/wiki/Tallow\"",
			"search \"x\" | summarize n = count(), by: {host} | chart bar",
			NULL
		};
		guint c;

		g_string_append(out, "<section class=\"infobox lql-cheats\"><h2>LQL</h2><ul>");
		for (c = 0; cheats[c] != NULL; c++) {
			g_autofree gchar *html = web_lql_highlight_html(job->app, cheats[c]);

			g_string_append_printf(out, "<li><code class=\"lql-code\">%s</code></li>", html);
		}
		{
			g_autofree gchar *html = web_lql_highlight_html(job->app, "gtk docs | filter intitle(\"list\")");

			g_string_append_printf(out, "<li><code class=\"lql-code\">%s</code> in the search box</li>", html);
		}
		g_string_append(out, "</ul></section>");
	}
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
	job->preview = query_preview(request);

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

/* ------------------------------------------------------------------------ */
/* Highlighting and editor assistance                                       */
/* ------------------------------------------------------------------------ */

/*
 * The search box and the /query editor show LQL highlighted while it is
 * typed, with a completion popup (app.js). The browser asks
 * GET /query/assist?q=TEXT&pos=CURSOR&mode=search|query and gets:
 *
 *   lql          whether TEXT is LQL (in the search box: "lql:" or the
 *                pipe shorthand; on /query: always)
 *   html         TEXT highlighted (liblql's lql-KIND classes)
 *   completions  [{label, kind, detail, documentation, insert}] for the
 *                word at CURSOR, replacing [from, to)
 *   signature    {label, parameters, active, documentation} inside a call
 *   diagnostic   {message, from, to, at_end} what preparing reports
 *
 * Positions are UTF-16 units, as browsers count. The analysis runs on the
 * query lrs_lql_split() derives from TEXT (`search "gtk" | ...` for
 * "gtk | ...") and is mapped back. Nothing runs and nothing leaves the
 * server, so the route needs no rate limit beyond the query length cap.
 */

typedef struct
{
	guint  offset;      /* in the text */
	guint  length;
	const gchar *klass;
} TextSpan;

/* Highlighted HTML of @text, where @query (from lrs_lql_split) lines up
 * with it from @text_start / @query_start; the diagnostic range, if any,
 * gets the class lql-diag too. */
static gchar *
mapped_html(
	LqlEnvironment  *env,
	const gchar     *text,
	const gchar     *query,
	guint            text_start,
	guint            query_start,
	guint            diag_offset,
	guint            diag_length
){
	g_autoptr(GPtrArray) spans = lql_highlight(env, query);
	g_autoptr(GArray) mapped = g_array_new(FALSE, FALSE, sizeof(TextSpan));
	GString *out = g_string_new(NULL);
	gsize len = strlen(text);
	const gchar *lead = text;
	guint at = 0;
	guint i;

	/* the part before the mapped region: "lql:" and the shorthand's text */
	while (g_ascii_isspace(*lead))
		lead++;
	if (text_start > 0) {
		TextSpan span;

		if (g_ascii_strncasecmp(lead, LRS_LQL_PREFIX, strlen(LRS_LQL_PREFIX)) == 0) {
			span.offset = (guint)(lead - text);
			span.length = (guint)strlen(LRS_LQL_PREFIX);
			span.klass = "lql-keyword";
			g_array_append_val(mapped, span);
			lead += strlen(LRS_LQL_PREFIX);
		}
		while (g_ascii_isspace(*lead))
			lead++;
		if ((guint)(lead - text) < text_start) {
			span.offset = (guint)(lead - text);
			span.length = text_start - span.offset;
			span.klass = "lql-text";
			g_array_append_val(mapped, span);
		}
	}
	for (i = 0; i < spans->len; i++) {
		LqlHighlightSpan *s = g_ptr_array_index(spans, i);
		TextSpan span;

		if (s->offset < query_start)
			continue;
		span.offset = s->offset - query_start + text_start;
		span.length = s->length;
		if (span.offset + span.length > len)
			continue;
		span.klass = lql_highlight_kind_to_string(s->kind);
		g_array_append_val(mapped, span);
	}

	for (i = 0; i < mapped->len; i++) {
		TextSpan *span = &g_array_index(mapped, TextSpan, i);
		g_autofree gchar *gap = NULL;
		g_autofree gchar *body = NULL;
		g_autofree gchar *chunk = NULL;
		gboolean diag = diag_length > 0 && span->offset < diag_offset + diag_length &&
		                diag_offset < span->offset + span->length;

		if (span->offset < at)
			continue;
		gap = g_strndup(text + at, span->offset - at);
		chunk = web_escape(gap);
		g_string_append(out, chunk);
		body = g_strndup(text + span->offset, span->length);
		g_clear_pointer(&chunk, g_free);
		chunk = web_escape(body);
		g_string_append_printf(out, "<span class=\"%s%s%s\">%s</span>",
		                       g_str_has_prefix(span->klass, "lql-") ? "" : "lql-", span->klass,
		                       diag ? " lql-diag" : "", chunk);
		at = span->offset + span->length;
	}
	{
		g_autofree gchar *rest = g_strdup(text + at);
		g_autofree gchar *chunk = web_escape(rest);

		g_string_append(out, chunk);
	}
	return g_string_free(out, FALSE);
}

/**
 * web_lql_highlight_html:
 * @app: the application
 * @text: LQL text (or search box text using "lql:" or the shorthand)
 *
 * Returns: (transfer full): @text as highlighted HTML, for <pre class="lql-code">
 */
gchar *
web_lql_highlight_html(
	WebApp       *app,
	const gchar  *text
){
	LqlEnvironment *env = lrs_context_get_lql_environment(app->context);
	g_autofree gchar *query = NULL;
	guint text_start = 0;
	guint query_start = 0;

	(void)lrs_lql_split(env, text != NULL ? text : "", TRUE, &query, &text_start, &query_start);
	return mapped_html(env, text != NULL ? text : "", query, text_start, query_start, 0, 0);
}

/* The argument labels of "name(a: T, b: U) -> R". */
static void
add_signature_parameters(
	JsonBuilder  *b,
	const gchar  *signature
){
	const gchar *open = signature != NULL ? strchr(signature, '(') : NULL;
	const gchar *p;
	const gchar *start;
	gint depth = 0;

	json_builder_begin_array(b);
	if (open != NULL) {
		start = open + 1;
		for (p = start; *p != '\0'; p++) {
			if (*p == '(' || *p == '[' || *p == '{')
				depth++;
			else if ((*p == ')' || *p == ']' || *p == '}') && depth > 0)
				depth--;
			else if (depth == 0 && (*p == ',' || *p == ')')) {
				g_autofree gchar *label = g_strstrip(g_strndup(start, (gsize)(p - start)));

				if (label[0] != '\0')
					json_builder_add_string_value(b, label);
				if (*p == ')')
					break;
				start = p + 1;
			}
		}
	}
	json_builder_end_array(b);
}

/* While a command is being typed after the last "|" ("gtk docs | fi"),
 * the shorthand cannot be recognised yet; the editor treats it as LQL so
 * the command completes. Same alignment as lrs_lql_split(). */
static gboolean
split_partial(
	LqlEnvironment  *env,
	const gchar     *text,
	gchar          **out_query,
	guint           *out_text_start,
	guint           *out_query_start
){
	const gchar *pipe = strrchr(text, '|');
	const gchar *p;
	const gchar *word;
	gsize word_len;
	g_autofree gchar *left = NULL;
	g_autofree gchar *quoted = NULL;
	gboolean known = FALSE;

	if (pipe == NULL)
		return FALSE;
	for (p = pipe + 1; *p == ' ' || *p == '\t'; p++)
		;
	word = p;
	while (g_ascii_islower(*p) || g_ascii_isdigit(*p) || *p == '_')
		p++;
	word_len = (gsize)(p - word);
	while (g_ascii_isspace(*p))
		p++;
	if (*p != '\0')
		return FALSE;
	left = g_strstrip(g_strndup(text, (gsize)(pipe - text)));
	if (left[0] == '\0')
		return FALSE;
	/* a prefix of some command (or nothing yet after the "|") */
	if (word_len == 0) {
		known = TRUE;
	} else {
		g_autoptr(GPtrArray) commands = lql_environment_list_commands(env);
		guint i;

		for (i = 0; i < commands->len && !known; i++)
			known = strncmp(lql_command_get_name(g_ptr_array_index(commands, i)), word, word_len) == 0;
	}
	if (!known)
		return FALSE;
	quoted = lrs_lql_quote(left);
	*out_query = g_strdup_printf("%s %s %s", LRS_LQL_SEARCH_COMMAND, quoted, pipe);
	*out_text_start = (guint)(pipe - text);
	*out_query_start = (guint)(strlen(LRS_LQL_SEARCH_COMMAND) + 1 + strlen(quoted) + 1);
	return TRUE;
}

static HtmxResponse *
handle_assist(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	LqlEnvironment *env;
	const gchar *q = htmx_request_get_query_param(request, "q");
	const gchar *pos_text = htmx_request_get_query_param(request, "pos");
	gboolean query_mode = g_strcmp0(htmx_request_get_query_param(request, "mode"), "query") == 0;
	g_autoptr(JsonBuilder) b = json_builder_new();
	g_autoptr(GPtrArray) diagnostics = NULL;
	g_autoptr(GPtrArray) items = NULL;
	g_autoptr(LqlFunction) function = NULL;
	g_autofree gchar *query = NULL;
	g_autofree gchar *html = NULL;
	LqlDiagnostic *diagnostic = NULL;
	guint text_start = 0;
	guint query_start = 0;
	guint cursor;
	guint query_cursor = 0;
	guint argument = 0;
	gboolean mapped_cursor;
	guint diag_offset = 0;
	guint diag_length = 0;
	gboolean diag_at_end = FALSE;
	guint i;

	(void)params;
	if (!lrs_config_get_bool(web_app_config(app), "lql.enabled"))
		return web_json_error(403, "forbidden", "LQL is disabled on this server (lql.enabled)");
	if (q == NULL)
		q = "";
	if ((gint64)strlen(q) > lrs_config_get_int(web_app_config(app), "lql.max_query_chars"))
		return web_json_error(413, "too_large", "the query is longer than lql.max_query_chars");
	env = lrs_context_get_lql_environment(app->context);

	/* not LQL (a plain search): say so and nothing else */
	if (!lrs_lql_split(env, q, query_mode, &query, &text_start, &query_start) &&
	    !split_partial(env, q, &query, &text_start, &query_start)) {
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "lql");
		json_builder_add_boolean_value(b, FALSE);
		json_builder_end_object(b);
		{
			g_autoptr(JsonNode) root = json_builder_get_root(b);

			return web_json_response(root, 200);
		}
	}
	cursor = lql_text_utf16_to_offset(q, pos_text != NULL ? (guint)g_ascii_strtoull(pos_text, NULL, 10)
	                                                      : (guint)G_MAXINT);
	/* "lql: plain words" lines nothing up: no completions there */
	mapped_cursor = cursor >= text_start &&
	                !(query_start > 0 && query_start >= strlen(query) && text_start >= strlen(q));
	if (mapped_cursor)
		query_cursor = MIN(cursor - text_start + query_start, (guint)strlen(query));

	/* what preparing the query reports, placed in the text */
	diagnostics = lql_assist_diagnose(env, query, NULL);
	if (diagnostics->len > 0) {
		diagnostic = g_ptr_array_index(diagnostics, 0);
		{
			gsize trimmed = strlen(query);

			while (trimmed > 0 && g_ascii_isspace(query[trimmed - 1]))
				trimmed--;
			/* "expected ..., found end of query" while typing */
			diag_at_end = diagnostic->offset >= trimmed && diagnostic->length == 0;
		}
		if (diagnostic->offset >= query_start) {
			diag_offset = diagnostic->offset - query_start + text_start;
			diag_length = diagnostic->length;
		} else {
			diag_offset = text_start;
			diag_length = 0;
		}
		diag_offset = MIN(diag_offset, (guint)strlen(q));
	}
	html = mapped_html(env, q, query, text_start, query_start, diag_offset, diag_at_end ? 0 : diag_length);
	if (mapped_cursor) {
		items = lql_assist_complete(env, query, query_cursor);
		function = lql_assist_signature(env, query, query_cursor, &argument);
	}

	json_builder_begin_object(b);
	json_builder_set_member_name(b, "lql");
	json_builder_add_boolean_value(b, TRUE);
	json_builder_set_member_name(b, "html");
	json_builder_add_string_value(b, html);

	/* completions: one replaced range for all */
	json_builder_set_member_name(b, "completions");
	json_builder_begin_array(b);
	for (i = 0; items != NULL && i < items->len && i < 60; i++) {
		LqlCompletion *item = g_ptr_array_index(items, i);

		json_builder_begin_object(b);
		json_builder_set_member_name(b, "label");
		json_builder_add_string_value(b, item->label);
		json_builder_set_member_name(b, "kind");
		json_builder_add_string_value(b, lql_completion_kind_to_string(item->kind));
		json_builder_set_member_name(b, "detail");
		if (item->detail != NULL)
			json_builder_add_string_value(b, item->detail);
		else
			json_builder_add_null_value(b);
		json_builder_set_member_name(b, "documentation");
		if (item->documentation != NULL)
			json_builder_add_string_value(b, item->documentation);
		else
			json_builder_add_null_value(b);
		json_builder_set_member_name(b, "insert");
		json_builder_add_string_value(b, item->insert_text);
		json_builder_end_object(b);
	}
	json_builder_end_array(b);
	{
		guint from = cursor;
		guint to = cursor;

		if (items != NULL && items->len > 0) {
			LqlCompletion *first = g_ptr_array_index(items, 0);

			if (first->offset >= query_start) {
				from = first->offset - query_start + text_start;
				to = from + first->length;
			}
		}
		json_builder_set_member_name(b, "from");
		json_builder_add_int_value(b, lql_text_offset_to_utf16(q, from));
		json_builder_set_member_name(b, "to");
		json_builder_add_int_value(b, lql_text_offset_to_utf16(q, to));
	}

	/* signature help */
	json_builder_set_member_name(b, "signature");
	if (function != NULL) {
		const gchar *signature = lql_function_get_signature(function) != NULL
			? lql_function_get_signature(function) : lql_function_get_name(function);

		json_builder_begin_object(b);
		json_builder_set_member_name(b, "label");
		json_builder_add_string_value(b, signature);
		json_builder_set_member_name(b, "parameters");
		add_signature_parameters(b, signature);
		json_builder_set_member_name(b, "active");
		json_builder_add_int_value(b, argument);
		json_builder_set_member_name(b, "documentation");
		if (lql_function_get_description(function) != NULL)
			json_builder_add_string_value(b, lql_function_get_description(function));
		else
			json_builder_add_null_value(b);
		json_builder_end_object(b);
	} else {
		json_builder_add_null_value(b);
	}

	/* the diagnostic */
	json_builder_set_member_name(b, "diagnostic");
	if (diagnostic != NULL) {
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "message");
		json_builder_add_string_value(b, diagnostic->message);
		json_builder_set_member_name(b, "from");
		json_builder_add_int_value(b, lql_text_offset_to_utf16(q, diag_offset));
		json_builder_set_member_name(b, "to");
		json_builder_add_int_value(b, lql_text_offset_to_utf16(q, MIN(diag_offset + diag_length, (guint)strlen(q))));
		json_builder_set_member_name(b, "at_end");
		json_builder_add_boolean_value(b, diag_at_end);
		json_builder_end_object(b);
	} else {
		json_builder_add_null_value(b);
	}
	json_builder_end_object(b);
	{
		g_autoptr(JsonNode) root = json_builder_get_root(b);

		return web_json_response(root, 200);
	}
}

/* GET /api/v1/query/environment: the lql-environment/1 description, for
 * lql-language-server and `libresearch --server ... query --describe`. */
static HtmxResponse *
handle_environment(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	g_autofree gchar *json = NULL;
	HtmxResponse *response;

	(void)request;
	(void)params;
	if (!lrs_config_get_bool(web_app_config(app), "lql.enabled"))
		return web_json_error(403, "forbidden", "LQL is disabled on this server (lql.enabled)");
	json = lql_environment_describe(lrs_context_get_lql_environment(app->context));
	response = htmx_response_new_with_content(json);
	htmx_response_set_content_type(response, "application/json; charset=utf-8");
	htmx_response_add_header(response, "Cache-Control", "no-store");
	return response;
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
 * Adds /api/v1/query, /api/v1/query/environment, /query and /query/assist.
 */
void
web_query_register(
	WebApp      *app,
	HtmxRouter  *router
){
	htmx_router_get(router, "/api/v1/query/environment", handle_environment, app);
	htmx_router_get(router, "/api/v1/query", handle_api_query, app);
	htmx_router_get(router, "/query/assist", handle_assist, app);
	htmx_router_get(router, "/query", handle_query_page, app);
}
