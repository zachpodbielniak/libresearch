/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* web-wiki.c - /wiki: search Wikipedia and read the articles right here */

#include "web-app.h"

#include <string.h>

/*
 * GET /wiki[?q=TEXT][&p=N][&lang=TAG]
 *     Without q, the search box. With it, one page of articles found by
 *     the engines in wiki.engines (Wikipedia by default) and by nothing
 *     else: no bang, infobox, disabled engine or domain block of the
 *     visitor's changes what is asked. Each title opens the article in the
 *     reader (/read), whose links lead to further articles there.
 *
 * Another wiki joins the page through configuration: an engine for it
 * (engines.ID) named in wiki.engines, and its host in
 * reader.mediawiki_hosts, or any site a reader adapter knows. An article
 * the reader cannot show here (a public instance without
 * reader.allow_public, a confidential engine) links to the original.
 *
 * The page counts against rate_limit.search_per_minute, like /search.
 */

typedef struct
{
	WebApp             *app;
	SoupServerMessage  *message;
	WebPrefs           *prefs;
	gchar              *lang;      /* as asked for in the URL, or NULL */
} WikiJob;

static void
wiki_job_free(
	WikiJob  *job
){
	g_object_unref(job->message);
	web_prefs_free(job->prefs);
	g_free(job->lang);
	g_free(job);
}

/* ------------------------------------------------------------------------ */
/* Rendering                                                                */
/* ------------------------------------------------------------------------ */

/* The names of the engines the page searches: "Wikipedia, ArchWiki". */
static gchar *
engine_names(
	WebApp  *app
){
	const gchar * const *ids = lrs_config_get_strv(web_app_config(app), "wiki.engines");
	GString *out = g_string_new(NULL);
	guint i;

	for (i = 0; ids != NULL && ids[i] != NULL; i++) {
		LrsEngine *engine = lrs_context_get_engine(app->context, ids[i]);
		const gchar *name = engine != NULL ? lrs_engine_get_name(engine) : ids[i];

		g_string_append_printf(out, "%s%s", out->len > 0 ? ", " : "", name);
	}
	return g_string_free(out, FALSE);
}

static void
render_form(
	GString      *out,
	WebApp       *app,
	const gchar  *q,
	const gchar  *lang
){
	g_autofree gchar *names = engine_names(app);
	g_autofree gchar *label = web_escape(names);
	g_autofree gchar *value = web_escape(q != NULL ? q : "");

	g_string_append_printf(out,
		"<form class=\"reader-form\" method=\"get\" action=\"/wiki\" role=\"search\">"
		"<label for=\"wiki-q\">Search %s and read the articles here</label>"
		"<div class=\"reader-form-row\"><input id=\"wiki-q\" type=\"search\" name=\"q\" required "
		"autocomplete=\"off\" placeholder=\"Beef tallow\" value=\"%s\"%s>",
		label, value, q == NULL ? " autofocus" : "");
	if (lang != NULL) {
		g_autofree gchar *tag = web_escape(lang);

		g_string_append_printf(out, "<input type=\"hidden\" name=\"lang\" value=\"%s\">", tag);
	}
	g_string_append(out, "<button type=\"submit\">Search</button></div></form>\n");
}

/* One article: the title opens it in the reader, "Original" the site. */
static void
render_article(
	GString            *out,
	WikiJob            *job,
	LrsSearchResponse  *response,
	LrsResult          *result
){
	gboolean readable = !response->query->confidential &&
	                    lrs_reader_can_read(web_app_config(job->app), result->url);
	g_autofree gchar *original = web_safe_url(result->url);
	g_autofree gchar *reader = readable ? web_reader_href(result->url) : NULL;
	g_autofree gchar *href = reader != NULL ? web_escape(reader) : NULL;
	g_autofree gchar *title = web_escape(result->title);
	g_autofree gchar *shown = lrs_url_display(result->url);
	g_autofree gchar *site = web_escape(shown);

	g_string_append_printf(out, "<article class=\"result\"><div class=\"crumb\"><span class=\"site\">%s</span></div>",
	                       site);
	if (href != NULL)
		g_string_append_printf(out, "<h3><a href=\"%s\">%s</a></h3>", href, title);
	else
		g_string_append_printf(out, "<h3><a href=\"%s\" rel=\"noreferrer\">%s</a></h3>", original, title);
	if (result->snippet != NULL) {
		g_autofree gchar *snippet = web_highlight(result->snippet, response->query->text);

		g_string_append_printf(out, "<p>%s</p>", snippet);
	}
	if (href != NULL)
		g_string_append_printf(out, "<div class=\"facts\"><a class=\"reader-link\" href=\"%s\" rel=\"noreferrer\">"
		                       "Original</a></div>", original);
	g_string_append(out, "</article>\n");
}

static void
render_page_link(
	GString            *out,
	WikiJob            *job,
	LrsSearchResponse  *response,
	guint               page,
	const gchar        *label
){
	g_autofree gchar *q = g_uri_escape_string(response->query->text, NULL, FALSE);
	g_autofree gchar *lang = job->lang != NULL ? g_uri_escape_string(job->lang, NULL, FALSE) : NULL;
	g_autofree gchar *href = g_strdup_printf("/wiki?q=%s&p=%u%s%s", q, page, lang != NULL ? "&lang=" : "",
	                                         lang != NULL ? lang : "");
	g_autofree gchar *escaped = web_escape(href);

	g_string_append_printf(out, "<a class=\"button\" href=\"%s\">%s</a>", escaped, label);
}

static void
render_results(
	GString            *out,
	WikiJob            *job,
	LrsSearchResponse  *response
){
	guint page = response->query->page;
	guint i;

	/* an engine that failed is named with its reason */
	for (i = 0; i < response->statuses->len; i++) {
		LrsEngineStatus *s = g_ptr_array_index(response->statuses, i);
		g_autofree gchar *name = web_escape(s->engine_name != NULL ? s->engine_name : s->engine_id);
		g_autofree gchar *why = web_escape(s->message != NULL ? s->message : lrs_engine_state_to_string(s->state));

		if (s->state != LRS_ENGINE_STATE_OK && s->state != LRS_ENGINE_STATE_EMPTY)
			g_string_append_printf(out, "<div class=\"notice error\"><strong>%s did not answer.</strong><br>%s</div>\n",
			                       name, why);
	}
	if (response->results->len == 0 && response->hidden->len == 0 && !lrs_search_response_all_failed(response))
		g_string_append(out, "<div class=\"notice\">No articles found.</div>\n");

	g_string_append(out, "<section class=\"results\">\n");
	for (i = 0; i < response->results->len; i++)
		render_article(out, job, response, g_ptr_array_index(response->results, i));
	/* what a relevance filter set aside is one click away, as on /search */
	if (response->hidden->len > 0) {
		g_autofree gchar *raw = lrs_search_response_describe_hidden(response);
		g_autofree gchar *label = web_escape(raw);

		g_string_append_printf(out, "<details class=\"hidden-results\"><summary>Show the %s</summary>", label);
		for (i = 0; i < response->hidden->len; i++)
			render_article(out, job, response, g_ptr_array_index(response->hidden, i));
		g_string_append(out, "</details>\n");
	}
	g_string_append(out, "</section>\n<nav class=\"pager\">");
	if (page > 1)
		render_page_link(out, job, response, page - 1, "\xe2\x86\x90 Previous");
	if (response->results->len > 0 && page < LRS_QUERY_MAX_PAGE)
		render_page_link(out, job, response, page + 1, "Next \xe2\x86\x92");
	g_string_append(out, "</nav>\n");
}

/* ------------------------------------------------------------------------ */
/* Handling                                                                 */
/* ------------------------------------------------------------------------ */

static void
on_articles(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	WikiJob *job = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(LrsSearchResponse) response = NULL;
	g_autoptr(GString) out = NULL;
	g_autofree gchar *title = NULL;

	response = lrs_search_service_search_finish(LRS_SEARCH_SERVICE(source), result, &error);
	if (response == NULL) {
		g_autofree gchar *html = web_render_error_page(job->app, job->prefs, "Wiki search failed", error->message);

		web_finish_message(job->message, web_status_for_error(error), "text/html; charset=utf-8",
		                   html, strlen(html));
		wiki_job_free(job);
		return;
	}
	out = g_string_new(NULL);
	title = g_strdup_printf("%s (wiki)", response->query->text);
	web_page_open(out, job->app, job->prefs, title);
	web_page_topbar(out, job->prefs, NULL, job->prefs->category);
	g_string_append(out, "<main class=\"page reader-page\">\n");
	render_form(out, job->app, response->query->text, job->lang);
	render_results(out, job, response);
	g_string_append(out, "</main>\n");
	web_page_close(out);
	web_finish_message(job->message, 200, "text/html; charset=utf-8", out->str, out->len);
	wiki_job_free(job);
}

/* @q without its bangs: they would take the search away from the wikis. */
static gchar *
without_bangs(
	WebApp       *app,
	const gchar  *q
){
	LrsBangTable *bangs = lrs_context_get_bangs(app->context);
	gchar *text = g_strdup(q);

	for (;;) {
		g_autofree gchar *rest = NULL;
		gboolean lucky = FALSE;

		if (lrs_bang_table_extract(bangs, text, &rest, &lucky) == NULL && !lucky)
			return g_strstrip(text);
		g_free(text);
		text = g_steal_pointer(&rest);
	}
}

static HtmxResponse *
handle_wiki(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	const gchar * const *engines = lrs_config_get_strv(web_app_config(app), "wiki.engines");
	const gchar *q = htmx_request_get_query_param(request, "q");
	const gchar *lang = htmx_request_get_query_param(request, "lang");
	g_autoptr(WebPrefs) prefs = web_prefs_from_request(app, request);
	g_autofree gchar *text = NULL;
	g_autoptr(LrsQuery) query = NULL;
	g_autoptr(LrsLens) lens = NULL;
	g_autoptr(GError) error = NULL;
	WikiJob *job;

	(void)params;
	if (lang != NULL && lang[0] == '\0')
		lang = NULL;
	if (engines == NULL || engines[0] == NULL) {
		g_autofree gchar *html = web_render_error_page(app, prefs, "No wiki search here",
		                                               "This instance has no wiki to search (wiki.engines).");
		g_autoptr(GString) out = g_string_new(html);

		return web_html_response(out, 404);
	}
	text = q != NULL ? without_bangs(app, q) : NULL;
	if (text == NULL || text[0] == '\0') {
		g_autoptr(GString) out = g_string_new(NULL);

		web_page_open(out, app, prefs, "Wiki");
		web_page_topbar(out, prefs, NULL, prefs->category);
		g_string_append(out, "<main class=\"page reader-page\">\n");
		render_form(out, app, NULL, lang);
		g_string_append(out, "</main>\n");
		web_page_close(out);
		return web_html_response(out, 200);
	}

	/* the page, language and validation of any search; the wikis' engines */
	query = web_query_from_request(app, request, prefs, TRUE, &error);
	if (query == NULL) {
		g_autofree gchar *html = web_render_error_page(app, prefs, "Invalid search", error->message);
		g_autoptr(GString) out = g_string_new(html);

		return web_html_response(out, 400);
	}
	lrs_query_set_text(query, text);
	lrs_query_set_engines(query, engines);
	lrs_query_set_disabled_engines(query, NULL);
	query->category = LRS_CATEGORY_WEB;
	query->infoboxes = FALSE;
	lens = lrs_lens_new();

	job = g_new0(WikiJob, 1);
	job->app = app;
	job->message = g_object_ref(htmx_request_get_message(request));
	job->prefs = g_steal_pointer(&prefs);
	job->lang = g_strdup(lang);
	soup_server_message_pause(job->message);
	lrs_search_service_search_async(app->service, query, lens, NULL, on_articles, job);
	return htmx_response_new_streaming();
}

/**
 * web_wiki_register:
 * @app: the application
 * @router: the router
 *
 * Registers /wiki.
 */
void
web_wiki_register(
	WebApp      *app,
	HtmxRouter  *router
){
	htmx_router_get(router, "/wiki", handle_wiki, app);
}
