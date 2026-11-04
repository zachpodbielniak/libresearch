/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* web-research.c - research mode over HTTP: /research and /api/v1/research */

#include "web-app.h"

#include <string.h>

/*
 * Research mode is the research module's (an opt-in AI module); the
 * daemon only knows its LQL command and the shape of its table
 * (lrs-lql-research.c), so these routes work whichever module answers:
 *
 *   /research          the page: a question box and a "deep" switch; the
 *                      form posts to the module's /x/research/start, whose
 *                      fragment polls itself until the answer is written.
 *                      ?q= prefills the question (the results page links
 *                      here); nothing starts until the visitor asks.
 *   /api/v1/research   ?q= &pages=N &deep=1 &format=json|yaml|org|
 *                      markdown|text, plus the usual search parameters
 *                      (category, engines, lang, ...): runs the LQL
 *                      `research "q", pages: N, deep: true` and answers
 *                      the "libresearch.research/1" document (or the
 *                      format asked for). Rate limited like /api/v1/query.
 *
 * web_research_render_answer() is how /query shows a research table: the
 * answer as escaped text with [n] linked to its sources. It renders no
 * HTML from the table, since a query can put anything in it.
 */

#define EXAMPLE_QUESTION "How do GObject toggle references work, and when should I use them?"

/* ------------------------------------------------------------------------ */
/* Showing an answer from its table                                         */
/* ------------------------------------------------------------------------ */

static const gchar *
row_string(
	LqlRecord    *row,
	const gchar  *name
){
	LqlValue *value = lql_record_get(row, name);

	if (value == NULL || lql_value_get_value_type(value) != LQL_VALUE_TYPE_STRING)
		return NULL;
	return lql_value_get_string(value);
}

/* The URL of source @n in @table, or NULL. */
static const gchar *
source_url(
	LqlTable  *table,
	guint64    n
){
	guint i;

	for (i = 1; i < lql_table_get_n_rows(table); i++) {
		LqlRecord *row = lql_table_get_row(table, i);
		LqlValue *number = lql_record_get(row, "n");

		if (number != NULL && lql_value_get_value_type(number) == LQL_VALUE_TYPE_INT &&
		    (guint64)lql_value_get_int(number) == n)
			return row_string(row, "url");
	}
	return NULL;
}

/**
 * web_research_render_answer:
 * @out: the page being built
 * @table: an LQL result
 *
 * Appends a research answer: the question, the answer as escaped text
 * (paragraphs and line breaks kept, [n] linked to the source's URL when
 * it is http(s)) and the numbered sources.
 *
 * Returns: %TRUE if @table was a research answer and was rendered
 */
gboolean
web_research_render_answer(
	GString   *out,
	LqlTable  *table
){
	LqlRecord *answer;
	const gchar *p;
	g_autofree gchar *question = NULL;
	guint i;

	if (!lrs_lql_table_is_research(table))
		return FALSE;
	answer = lql_table_get_row(table, 0);
	question = web_escape(row_string(answer, "title") != NULL ? row_string(answer, "title") : "");
	g_string_append_printf(out, "<article class=\"research-run\"><h2 class=\"research-q\">%s</h2>"
	                       "<div class=\"research-answer ai-turn\"><p>", question);

	/* the answer: escaped, with citations linked */
	for (p = row_string(answer, "text"); *p != '\0'; ) {
		if (p[0] == '[' && g_ascii_isdigit(p[1])) {
			const gchar *q = p + 1;

			while (g_ascii_isdigit(*q) && q - p < 6)
				q++;
			if (*q == ']') {
				guint64 n = g_ascii_strtoull(p + 1, NULL, 10);
				/* web_safe_url() escapes, and gives "#" for anything not http(s) */
				g_autofree gchar *href = web_safe_url(source_url(table, n));

				if (g_strcmp0(href, "#") != 0) {
					g_string_append_printf(out, "<a class=\"ai-cite\" href=\"%s\" rel=\"noreferrer\">%"
					                       G_GUINT64_FORMAT "</a>", href, n);
				} else {
					g_string_append_printf(out, "[%" G_GUINT64_FORMAT "]", n);
				}
				p = q + 1;
				continue;
			}
		}
		if (p[0] == '\n' && p[1] == '\n') {
			g_string_append(out, "</p><p>");
			p += 2;
			continue;
		}
		if (p[0] == '\n') {
			g_string_append(out, "<br>");
			p++;
			continue;
		}
		switch (*p) {
		case '<': g_string_append(out, "&lt;"); break;
		case '>': g_string_append(out, "&gt;"); break;
		case '&': g_string_append(out, "&amp;"); break;
		case '"': g_string_append(out, "&quot;"); break;
		case '\'': g_string_append(out, "&#39;"); break;
		default: g_string_append_c(out, *p); break;
		}
		p++;
	}
	g_string_append(out, "</p></div><h3>Sources</h3><ol class=\"research-sources ai-sources\">");

	/* the sources */
	for (i = 1; i < lql_table_get_n_rows(table); i++) {
		LqlRecord *row = lql_table_get_row(table, i);
		const gchar *url = row_string(row, "url");
		g_autofree gchar *href = web_safe_url(url);
		g_autofree gchar *title = web_escape(row_string(row, "title") != NULL ? row_string(row, "title") :
		                                     url != NULL ? url : "");
		LqlValue *cited = lql_record_get(row, "cited");

		if (g_strcmp0(row_string(row, "kind"), "source") != 0)
			continue;
		g_string_append_printf(out, "<li><a href=\"%s\" rel=\"noreferrer\">%s</a>%s</li>", href, title,
		                       cited != NULL && lql_value_get_value_type(cited) == LQL_VALUE_TYPE_BOOLEAN &&
		                       !lql_value_get_boolean(cited) ? "<small class=\"research-uncited\">not cited</small>" : "");
	}
	g_string_append(out, "</ol></article>");
	return TRUE;
}

/* ------------------------------------------------------------------------ */
/* /research                                                                */
/* ------------------------------------------------------------------------ */

static HtmxResponse *
handle_research_page(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	g_autoptr(WebPrefs) prefs = web_prefs_from_request(app, request);
	const gchar *q = htmx_request_get_query_param(request, "q");
	const gchar *deep = htmx_request_get_query_param(request, "deep");
	g_autofree gchar *question = web_escape(q != NULL ? q : "");
	gboolean active = web_ext_find(app, "research") != NULL;
	g_autoptr(GString) out = g_string_new(NULL);

	(void)params;
	web_page_open(out, app, prefs, "Research");
	web_page_topbar(out, prefs, NULL, prefs->category);
	g_string_append(out, "<main class=\"page research-page\"><section class=\"results\">");
	if (!active) {
		g_string_append(out, "<div class=\"notice\"><strong>Research mode is not available here.</strong><br>"
		                     "It needs the research module: build with <code>make AI=1</code> and set "
		                     "<code>modules.research.enabled: true</code> (see <a href=\"/help\">help</a>)."
		                     "</div>");
	} else {
		g_autofree gchar *category = web_escape(lrs_category_to_string(prefs->category));

		g_string_append_printf(out,
			"<form class=\"research-form\" method=\"post\" action=\"/x/research/start\" "
			"hx-post=\"/x/research/start\" hx-target=\"#research-out\" hx-swap=\"innerHTML\">"
			"<label for=\"research-q\"><strong>Research a question</strong>: libresearch searches, reads "
			"the best pages and has the model write an answer citing them.</label>"
			"<textarea id=\"research-q\" name=\"q\" maxlength=\"2000\" required placeholder=\"%s\">%s</textarea>"
			"<input type=\"hidden\" name=\"category\" value=\"%s\">"
			"<div class=\"research-row\"><label><input type=\"checkbox\" name=\"deep\" value=\"1\"%s> "
			"Deep: follow-up searches the model writes, more pages</label>"
			"<button type=\"submit\">Research</button></div></form>"
			"<noscript><p class=\"notice\">The answer appears as it is written, which needs JavaScript "
			"(htmx); without it use <code>libresearch research</code> or /api/v1/research.</p></noscript>"
			"<div id=\"research-out\"></div>",
			EXAMPLE_QUESTION, question, category,
			g_strcmp0(deep, "1") == 0 || g_strcmp0(deep, "on") == 0 ? " checked" : "");
	}
	g_string_append(out, "</section><aside><section class=\"infobox\"><h2>How it works</h2><ol>"
	                     "<li>The question is searched like any query.</li>"
	                     "<li>The most relevant pages are read (a few per site at most).</li>"
	                     "<li>The model writes an answer from those pages only, citing them as [n].</li>"
	                     "<li>Citations of pages that were not read are removed.</li></ol>"
	                     "<p>Also: <code>libresearch research</code>, <code>/api/v1/research</code>, and the "
	                     "LQL command <code>research \"question\"</code>, which a saved query turns into a "
	                     "feed.</p></section></aside></main>\n");
	web_page_close(out);
	return web_html_response(out, 200);
}

/* ------------------------------------------------------------------------ */
/* /api/v1/research                                                         */
/* ------------------------------------------------------------------------ */

typedef struct
{
	SoupServerMessage  *message;
	LrsResearchFormat   format;
	gchar              *query;
} ResearchJob;

static void
research_job_free(
	ResearchJob  *job
){
	g_object_unref(job->message);
	g_free(job->query);
	g_free(job);
}

static void
finish_error(
	ResearchJob   *job,
	guint          status,
	const gchar   *code,
	const gchar   *message
){
	g_autoptr(JsonBuilder) b = json_builder_new();
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *text = NULL;

	json_builder_begin_object(b);
	json_builder_set_member_name(b, "error");
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "code");
	json_builder_add_string_value(b, code);
	json_builder_set_member_name(b, "message");
	json_builder_add_string_value(b, message);
	json_builder_end_object(b);
	json_builder_end_object(b);
	node = json_builder_get_root(b);
	text = lrs_json_to_string(node, FALSE);
	web_finish_message(job->message, status, "application/json; charset=utf-8", text, strlen(text));
}

static void
on_research_done(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	ResearchJob *job = user_data;
	g_autoptr(LrsLqlResult) out = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;

	out = lrs_lql_run_finish(LRS_CONTEXT(source), result, &error);
	if (out != NULL)
		text = lrs_lql_research_format(out->table, job->format, &error);
	if (text != NULL) {
		web_finish_message(job->message, 200, lrs_research_format_content_type(job->format), text, strlen(text));
	} else if (error->domain == LQL_ERROR && error->code == LQL_ERROR_LIMIT) {
		finish_error(job, 504, "timeout", error->message);
	} else if (error->domain == LQL_ERROR && error->code == LQL_ERROR_SOURCE) {
		/* busy, a confidential search, the model's failure */
		finish_error(job, strstr(error->message, "busy") != NULL ? 503 :
		             strstr(error->message, "confidential") != NULL ? 403 : 502,
		             "research_failed", error->message);
	} else {
		finish_error(job, web_status_for_error(error), "research_failed", error->message);
	}
	research_job_free(job);
}

static HtmxResponse *
handle_api_research(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	const gchar *q = htmx_request_get_query_param(request, "q");
	const gchar *pages = htmx_request_get_query_param(request, "pages");
	const gchar *deep = htmx_request_get_query_param(request, "deep");
	const gchar *format = htmx_request_get_query_param(request, "format");
	g_autoptr(WebPrefs) prefs = NULL;
	g_autoptr(LrsQuery) base = NULL;
	g_autoptr(LrsLens) lens = NULL;
	g_autoptr(GError) error = NULL;
	ResearchJob *job;
	guint64 n = 0;

	(void)params;
	if (web_ext_find(app, "research") == NULL)
		return web_json_error(404, "not_found", "research mode needs the research module "
		                      "(make AI=1, modules.research.enabled: true)");
	if (q == NULL || q[strspn(q, " \t\r\n")] == '\0' || strlen(q) > 2000)
		return web_json_error(400, "invalid_argument", "missing or too long query parameter 'q' (up to 2000 bytes)");
	if (pages != NULL && pages[0] != '\0' && !g_ascii_string_to_unsigned(pages, 10, 1, 20, &n, NULL))
		return web_json_error(400, "invalid_argument", "pages must be from 1 to 20");
	prefs = web_prefs_from_request(app, request);
	base = web_query_defaults_from_request(app, request, prefs, &error);
	if (base == NULL)
		return web_json_error(400, "invalid_argument", error->message);

	job = g_new0(ResearchJob, 1);
	job->format = LRS_RESEARCH_FORMAT_JSON;
	if (format != NULL && format[0] != '\0' && !lrs_research_format_from_string(format, &job->format)) {
		g_free(job);
		return web_json_error(400, "invalid_argument", "format must be json, yaml, org, markdown or text");
	}
	job->message = g_object_ref(htmx_request_get_message(request));
	job->query = lrs_lql_research_build_query(q, (gint)n, g_strcmp0(deep, "1") == 0 ||
	                                          g_strcmp0(deep, "true") == 0 || g_strcmp0(deep, "on") == 0);
	lens = web_lens_for(app, prefs);
	soup_server_message_pause(job->message);
	lrs_lql_run_async(app->context, job->query, base, lens, FALSE, NULL, on_research_done, job);
	return htmx_response_new_streaming();
}

/**
 * web_research_register:
 * @app: the application
 * @router: the router
 *
 * Registers /research and /api/v1/research.
 */
void
web_research_register(
	WebApp      *app,
	HtmxRouter  *router
){
	htmx_router_get(router, "/api/v1/research", handle_api_research, app);
	htmx_router_get(router, "/research", handle_research_page, app);
}
