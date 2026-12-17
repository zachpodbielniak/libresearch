/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* web-pages.c - server-rendered HTML pages (htmx enhanced) */

#include "web-app.h"

#include <string.h>

/*
 * Pages are built with GString and the escaping helpers in web-util.c:
 * every untrusted value goes through web_escape() (text and quoted
 * attributes) or web_safe_url() (links, which must also be http(s)).
 * There is no inline script or style anywhere, so the CSP can forbid both.
 *
 * Every page works without JavaScript. htmx adds: search suggestions,
 * loading the next page of results in place (infinite scroll), and
 * htmx-boosted settings saves.
 */

#define CSRF_COOKIE "lrs_csrf"

static const struct {
	LrsCategory   category;
	const gchar  *label;
} tabs[] = {
	{ LRS_CATEGORY_WEB, "Web" },
	{ LRS_CATEGORY_IMAGES, "Images" },
	{ LRS_CATEGORY_VIDEOS, "Videos" },
	{ LRS_CATEGORY_NEWS, "News" },
	{ LRS_CATEGORY_CODE, "Code" },
};

static const gchar *logo_svg =
	"<svg viewBox=\"0 0 64 64\" aria-hidden=\"true\"><circle cx=\"27\" cy=\"27\" r=\"17\" fill=\"none\" "
	"stroke=\"currentColor\" stroke-width=\"6\"/><path d=\"M40 40 L56 56\" stroke=\"currentColor\" "
	"stroke-width=\"7\" stroke-linecap=\"round\"/><circle cx=\"27\" cy=\"27\" r=\"6\" "
	"class=\"dot\" fill=\"currentColor\"/></svg>";

/* ------------------------------------------------------------------------ */
/* Shell                                                                    */
/* ------------------------------------------------------------------------ */

/**
 * web_page_open:
 * @out: the page being built
 * @app: the application
 * @prefs: the visitor's preferences (theme, accent)
 * @title: the page title, or "" for the site name alone
 *
 * Appends the document head and opens the body. The stylesheet and
 * script URLs carry ?v=@app's asset version, so a browser fetches them
 * again as soon as they change (an upgrade, or themes reloaded).
 */
void
web_page_open(
	GString       *out,
	WebApp        *app,
	WebPrefs      *prefs,
	const gchar   *title
){
	g_autofree gchar *site = web_escape(lrs_config_get_string(web_app_config(app), "ui.title"));
	g_autofree gchar *page_title = web_escape(title);
	g_autofree gchar *theme = web_escape(prefs->theme);
	g_autofree gchar *accent = web_escape(prefs->accent);

	g_string_append_printf(out,
		"<!doctype html>\n<html lang=\"en\" data-theme=\"%s\" data-accent=\"%s\">\n<head>\n"
		"<meta charset=\"utf-8\">\n"
		"<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n"
		"<meta name=\"referrer\" content=\"no-referrer\">\n"
		"<meta name=\"htmx-config\" content='{\"includeIndicatorStyles\":false,\"allowEval\":false}'>\n"
		"<title>%s%s%s</title>\n"
		"<link rel=\"icon\" href=\"/favicon.svg\" type=\"image/svg+xml\">\n"
		"<link rel=\"stylesheet\" href=\"/static/themes.css?v=%s\">\n"
		"<link rel=\"stylesheet\" href=\"/static/main.css?v=%s\">\n"
		"<link rel=\"search\" type=\"application/opensearchdescription+xml\" href=\"/opensearch.xml\" title=\"%s\">\n"
		"<script src=\"/static/htmx.min.js?v=%s\" defer></script>\n"
		"<script src=\"/static/app.js?v=%s\" defer></script>\n"
		"</head>\n<body>\n",
		theme, accent, page_title, page_title[0] != '\0' ? " \xe2\x80\x94 " : "", site,
		app->asset_version, app->asset_version, site, app->asset_version, app->asset_version);
}

/**
 * web_page_close:
 * @out: the page being built
 *
 * Appends the footer (with the wiki, help, settings and API links) and closes
 * the document.
 */
void
web_page_close(
	GString  *out
){
	g_string_append(out,
		"<footer>libresearch " LRS_VERSION " \xc2\xb7 "
		"<a href=\"/wiki\">wiki</a> \xc2\xb7 "
		"<a href=\"/help\">help</a> \xc2\xb7 "
		"<a href=\"/settings\">settings</a> \xc2\xb7 "
		"<a href=\"/api/v1/openapi.yaml\">API</a> \xc2\xb7 "
		"free software (AGPL-3.0-or-later) \xc2\xb7 no tracking</footer>\n"
		"</body>\n</html>\n");
}

/*
 * The search form; @category keeps the active tab on submit. The box is a
 * one-row textarea so LQL can span lines: app.js makes Enter submit and
 * Shift+Enter add a line, grows the box with its text, and the corner
 * handle resizes it. Without JavaScript the Search button submits. When
 * the text is LQL ("lql:" or the pipe shorthand) app.js highlights it in
 * the overlay <pre> and completes it from /query/assist.
 */
static void
search_form(
	GString      *out,
	WebPrefs     *prefs,
	const gchar  *value,
	LrsCategory   category,
	gboolean      autofocus
){
	g_autofree gchar *escaped = web_escape(value != NULL ? value : "");

	g_string_append_printf(out,
		"<form class=\"searchbox\" action=\"/search\" method=\"get\" role=\"search\">"
		"<div class=\"lql-input\">"
		"<textarea name=\"q\" rows=\"1\" placeholder=\"Search\xe2\x80\xa6 (Shift+Enter for a new line)\" "
		"aria-label=\"Search\" autocomplete=\"off\" spellcheck=\"false\" enterkeyhint=\"search\"%s",
		autofocus ? " autofocus" : "");
	if (prefs->autocomplete)
		g_string_append(out,
			" hx-get=\"/autocomplete\" hx-trigger=\"input changed delay:200ms\" "
			"hx-target=\"#suggestions\" hx-swap=\"innerHTML\"");
	g_string_append_printf(out,
		">%s</textarea>"
		"<pre class=\"lql-code lql-overlay\" aria-hidden=\"true\"></pre></div>"
		"<input type=\"hidden\" name=\"category\" value=\"%s\">"
		"<button type=\"submit\">Search</button>"
		"<ul id=\"suggestions\" class=\"suggestions\" role=\"listbox\"></ul>"
		"</form>",
		escaped, lrs_category_to_string(category));
}

/**
 * web_page_topbar:
 * @out: the page being built
 * @prefs: the visitor's preferences
 * @value: (nullable): text for the search box
 * @category: the category the form submits
 *
 * Appends the top bar: brand, search form and the wiki, saved, help and settings links.
 */
void
web_page_topbar(
	GString      *out,
	WebPrefs     *prefs,
	const gchar  *value,
	LrsCategory   category
){
	g_string_append_printf(out, "<header class=\"topbar\"><a class=\"brand\" href=\"/\">%s"
	                       "<span>libre<span class=\"dot\">search</span></span></a>", logo_svg);
	search_form(out, prefs, value, category, FALSE);
	g_string_append(out, "<nav class=\"toplinks\"><a href=\"/wiki\">Wiki</a><a href=\"/saved\">Saved</a><a href=\"/help\">Help</a><a href=\"/settings\">Settings</a></nav></header>\n");
}

static void
category_tabs(
	GString      *out,
	const gchar  *q,
	LrsCategory   active
){
	g_autofree gchar *encoded = g_uri_escape_string(q, NULL, FALSE);
	guint i;

	g_string_append(out, "<nav class=\"tabs\" aria-label=\"Categories\">");
	for (i = 0; i < G_N_ELEMENTS(tabs); i++) {
		g_autofree gchar *href = g_strdup_printf("/search?q=%s&category=%s", encoded,
		                                         lrs_category_to_string(tabs[i].category));
		g_autofree gchar *escaped = web_escape(href);

		g_string_append_printf(out, "<a href=\"%s\"%s>%s</a>", escaped,
		                       tabs[i].category == active ? " aria-current=\"page\"" : "",
		                       tabs[i].label);
	}
	g_string_append(out, "</nav>\n");
}

/**
 * web_html_response:
 * @out: a complete page
 * @status: the HTTP status
 *
 * Returns: (transfer full): an uncached text/html response for @out
 */
HtmxResponse *
web_html_response(
	GString  *out,
	guint     status
){
	HtmxResponse *response = htmx_response_new_with_content(out->str);

	htmx_response_set_status(response, status);
	htmx_response_set_content_type(response, "text/html; charset=utf-8");
	htmx_response_add_header(response, "Cache-Control", "no-store");
	return response;
}

/**
 * web_render_error_page:
 * @app: the application
 * @prefs: the visitor's preferences
 * @title: page title
 * @message: plain-text explanation
 *
 * Returns: (transfer full): a complete HTML page
 */
gchar *
web_render_error_page(
	WebApp        *app,
	WebPrefs      *prefs,
	const gchar   *title,
	const gchar   *message
){
	GString *out = g_string_new(NULL);
	g_autofree gchar *escaped = web_escape(message);
	g_autofree gchar *escaped_title = web_escape(title);

	web_page_open(out, app, prefs, title);
	web_page_topbar(out, prefs, NULL, prefs->category);
	g_string_append_printf(out, "<main class=\"page\"><section><div class=\"notice error\">"
	                       "<strong>%s</strong><br>%s</div><p><a href=\"/\">Back to search</a></p>"
	                       "</section></main>\n", escaped_title, escaped);
	web_page_close(out);
	return g_string_free(out, FALSE);
}

/* ------------------------------------------------------------------------ */
/* Home                                                                     */
/* ------------------------------------------------------------------------ */

static HtmxResponse *
handle_home(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	g_autoptr(WebPrefs) prefs = web_prefs_from_request(app, request);
	g_autoptr(GString) out = g_string_new(NULL);

	(void)params;
	web_page_open(out, app, prefs, "");
	g_string_append_printf(out, "<main class=\"home\"><a class=\"brand\" href=\"/\">%s"
	                       "<span>libre<span class=\"dot\">search</span></span></a>", logo_svg);
	search_form(out, prefs, NULL, prefs->category, TRUE);
	g_string_append(out,
		"<p class=\"hint\">Private metasearch. Try <code>!w</code>, <code>!gh</code> or "
		"<code>!img</code> bangs, <code>2^16</code>, <code>10 km to mi</code> or "
		"<code>define ephemeral</code>. Press <code>/</code> to search. "
		"<a href=\"/help\">How to use libresearch \xe2\x86\x92</a></p>"
		"</main>\n");
	web_page_close(out);
	return web_html_response(out, 200);
}

/* ------------------------------------------------------------------------ */
/* Results                                                                  */
/* ------------------------------------------------------------------------ */

static void
render_infobox(
	GString     *out,
	LrsInfobox  *box,
	WebPrefs    *prefs
){
	g_autofree gchar *provider = web_escape(box->provider);
	g_autofree gchar *title = web_escape(box->title);
	gboolean answer = box->body == NULL && box->image == NULL;
	guint i;

	g_string_append_printf(out, "<section class=\"infobox%s\"><div class=\"provider\">%s</div>",
	                       answer ? " answer" : "", provider);
	if (box->swatch != NULL) {
		guint8 r, g, b;

		/* re-validated: only a parsed colour reaches the attribute */
		if (lrs_colour_parse(box->swatch, &r, &g, &b))
			g_string_append_printf(out,
				"<svg class=\"swatch\" viewBox=\"0 0 10 2\" preserveAspectRatio=\"none\" aria-hidden=\"true\">"
				"<rect width=\"10\" height=\"2\" fill=\"#%02x%02x%02x\"/></svg>", r, g, b);
	}
	if (box->image != NULL) {
		g_autofree gchar *src = prefs->image_proxy ? web_proxy_url(box->image) : web_safe_url(box->image);

		if (src[0] != '\0' && g_strcmp0(src, "#") != 0)
			g_string_append_printf(out, "<img class=\"lead\" src=\"%s\" alt=\"\" loading=\"lazy\">", src);
	}
	if (box->subtitle != NULL) {
		g_autofree gchar *subtitle = web_escape(box->subtitle);

		g_string_append_printf(out, "<div class=\"subtitle\">%s</div>", subtitle);
	}
	g_string_append_printf(out, "<h2>%s</h2>", title);
	if (box->body != NULL) {
		g_autofree gchar *body = web_escape(box->body);

		g_string_append_printf(out, "<p>%s</p>", body);
	}
	if (box->fact_keys->len > 0) {
		g_string_append(out, "<dl>");
		for (i = 0; i < box->fact_keys->len; i++) {
			g_autofree gchar *key = web_escape(g_ptr_array_index(box->fact_keys, i));
			g_autofree gchar *value = web_escape(g_ptr_array_index(box->fact_values, i));

			g_string_append_printf(out, "<dt>%s</dt><dd>%s</dd>", key, value);
		}
		g_string_append(out, "</dl>");
	}
	if (box->url != NULL) {
		g_autofree gchar *url = web_safe_url(box->url);

		g_string_append_printf(out, "<a href=\"%s\" rel=\"noreferrer\">Read more \xe2\x86\x92</a>", url);
	}
	g_string_append(out, "</section>\n");
}

static void
render_engine_status(
	GString            *out,
	LrsSearchResponse  *response
){
	guint failed = lrs_search_response_count_failed(response);
	guint i;

	g_string_append_printf(out,
		"<details class=\"engines-status\"><summary>%u engine%s \xc2\xb7 %u failed \xc2\xb7 %"
		G_GINT64_FORMAT " ms</summary><ul>",
		response->statuses->len, response->statuses->len == 1 ? "" : "s", failed,
		response->elapsed_ms);
	for (i = 0; i < response->statuses->len; i++) {
		LrsEngineStatus *s = g_ptr_array_index(response->statuses, i);
		g_autofree gchar *name = web_escape(s->engine_name != NULL ? s->engine_name : s->engine_id);
		g_autofree gchar *message = web_escape(s->message);
		const gchar *state = lrs_engine_state_to_string(s->state);

		g_string_append_printf(out, "<li><span>%s</span><span class=\"state-%s\" title=\"%s\">%s%s</span></li>",
		                       name, state, message, state, s->cached ? " (cached)" : "");
	}
	g_string_append(out, "</ul></details>\n");
}

/*
 * Links to archived copies of a result, for pages that are gone, changed or
 * paywalled: the Wayback Machine's newest snapshot and archive.today's.
 * Either base URL can be emptied in the configuration to drop its link.
 */
static void
render_archive_links(
	GString      *out,
	WebApp       *app,
	const gchar  *url,
	const gchar  *target
){
	LrsConfig *config = web_app_config(app);
	g_autofree gchar *wayback = lrs_url_wayback(lrs_config_get_string(config, "archive.wayback_url"), url, NULL);
	g_autofree gchar *today = lrs_url_archive_today(lrs_config_get_string(config, "archive.today_url"), url);
	g_autofree gchar *wayback_href = wayback != NULL ? web_safe_url(wayback) : NULL;
	g_autofree gchar *today_href = today != NULL ? web_safe_url(today) : NULL;

	if (wayback_href == NULL && today_href == NULL)
		return;
	g_string_append(out, "<span class=\"archive\">archived:");
	if (wayback_href != NULL)
		g_string_append_printf(out, " <a href=\"%s\" rel=\"noreferrer\"%s title=\"Newest Wayback Machine snapshot\">"
		                       "Wayback</a>", wayback_href, target);
	if (wayback_href != NULL && today_href != NULL)
		g_string_append(out, " \xc2\xb7");
	if (today_href != NULL)
		g_string_append_printf(out, " <a href=\"%s\" rel=\"noreferrer\"%s title=\"Newest archive.today snapshot\">"
		                       "archive.today</a>", today_href, target);
	g_string_append(out, "</span>");
}

/*
 * One result card: favicon and breadcrumb (host emphasised), title,
 * snippet with the query words marked, then a facts row. The engine
 * chips are tinted when several engines agree on the result ("agree" for
 * two, "agree strong" for three or more), and dates read "Oct 17, 2026"
 * with the original timestamp kept in <time datetime>.
 */
static void
render_result(
	GString      *out,
	WebApp       *app,
	LrsResult    *result,
	WebPrefs     *prefs,
	const gchar  *query,
	gboolean      confidential
){
	g_autofree gchar *url = web_safe_url(result->url);
	g_autofree gchar *title = web_escape(result->title);
	g_autofree gchar *display_raw = lrs_url_display(result->url);
	g_autofree gchar *host = lrs_url_get_host(result->url);
	const gchar *path_sep = display_raw != NULL ? strstr(display_raw, " \xe2\x80\xba ") : NULL;
	const gchar *agree = result->engines->len >= 3 ? " agree strong" : result->engines->len == 2 ? " agree" : "";
	const gchar *target = prefs->new_tab ? " target=\"_blank\"" : "";
	gboolean media = result->thumbnail != NULL &&
		(result->category == LRS_CATEGORY_VIDEOS || result->category == LRS_CATEGORY_NEWS);
	GHashTableIter iter;
	gpointer key;
	gpointer value;
	guint i;

	g_string_append_printf(out, "<article class=\"result%s\">", media ? " media" : "");
	if (media) {
		g_autofree gchar *thumb = prefs->image_proxy ? web_proxy_url(result->thumbnail) :
			web_safe_url(result->thumbnail);

		if (thumb[0] != '\0' && g_strcmp0(thumb, "#") != 0)
			g_string_append_printf(out, "<a class=\"thumb\" href=\"%s\" rel=\"noreferrer\"%s>"
			                       "<img src=\"%s\" alt=\"\" loading=\"lazy\"></a>", url, target, thumb);
		g_string_append(out, "<div class=\"media-body\">");
	}
	g_string_append(out, "<div class=\"crumb\">");
	if (host != NULL && prefs->image_proxy) {
		g_autofree gchar *favicon_url = g_strdup_printf("https://%s/favicon.ico", host);
		g_autofree gchar *favicon = web_proxy_url(favicon_url);

		g_string_append_printf(out, "<img src=\"%s\" alt=\"\" loading=\"lazy\">", favicon);
	}
	/* "host › path › parts": the host stands out, the path is quieter */
	{
		g_autofree gchar *site_raw = path_sep != NULL ? g_strndup(display_raw, (gsize)(path_sep - display_raw)) :
			g_strdup(display_raw);
		g_autofree gchar *site = web_escape(site_raw);
		g_autofree gchar *path = web_escape(path_sep);

		g_string_append_printf(out, "<span class=\"site\">%s</span>", site);
		if (path_sep != NULL)
			g_string_append_printf(out, "<span class=\"path\">%s</span>", path);
		g_string_append(out, "</div>");
	}
	g_string_append_printf(out, "<h3><a href=\"%s\" rel=\"noreferrer\"%s>%s</a></h3>", url, target, title);
	if (result->snippet != NULL) {
		g_autofree gchar *snippet = web_highlight(result->snippet, query);

		g_string_append_printf(out, "<p>%s</p>", snippet);
	}
	g_string_append_printf(out, "<div class=\"facts\"><span class=\"engines%s\" title=\"Found by %u engine%s\">",
	                       agree, result->engines->len, result->engines->len == 1 ? "" : "s");
	for (i = 0; i < result->engines->len; i++) {
		g_autofree gchar *engine = web_escape(g_ptr_array_index(result->engines, i));

		g_string_append_printf(out, "<span>%s</span>", engine);
	}
	g_string_append(out, "</span>");
	if (result->published != NULL) {
		g_autofree gchar *published = web_escape(result->published);
		g_autofree gchar *friendly = web_friendly_date(result->published);

		g_string_append_printf(out, "<time datetime=\"%s\">%s</time>", published,
		                       friendly != NULL ? friendly : published);
	}
	if (result->author != NULL) {
		g_autofree gchar *author = web_escape(result->author);

		g_string_append_printf(out, "<span>by %s</span>", author);
	}
	g_hash_table_iter_init(&iter, result->extra);
	while (g_hash_table_iter_next(&iter, &key, &value)) {
		g_autofree gchar *k = web_escape(key);
		g_autofree gchar *v = NULL;

		if (lrs_url_is_http(value))
			continue; /* links (repository, discussion) are not shown as text */
		v = web_escape(value);
		g_string_append_printf(out, "<span>%s: %s</span>", k, v);
	}
	if (prefs->archive_links)
		render_archive_links(out, app, result->url, target);
	/* the reader view, for sites a reader adapter knows; never for
	 * confidential results, whose pages must not be fetched by us */
	if (!confidential && lrs_reader_can_read(web_app_config(app), result->url)) {
		g_autofree gchar *href = web_reader_href(result->url);
		g_autofree gchar *escaped = web_escape(href);

		g_string_append_printf(out, "<a class=\"reader-link\" href=\"%s\" title=\"Read it here, in libresearch's "
		                       "reader view\">Reader</a>", escaped);
	}
	web_ext_render_result_actions(out, app, result);
	g_string_append(out, "</div>");
	if (media)
		g_string_append(out, "</div>");
	g_string_append(out, "</article>\n");
}

static void
render_image(
	GString     *out,
	LrsResult   *result,
	WebPrefs    *prefs
){
	g_autofree gchar *url = web_safe_url(result->url);
	g_autofree gchar *title = web_escape(result->title);
	const gchar *source = result->thumbnail != NULL ? result->thumbnail : result->image;
	g_autofree gchar *thumb = source == NULL ? g_strdup("") :
		(prefs->image_proxy ? web_proxy_url(source) : web_safe_url(source));

	g_string_append_printf(out, "<figure><a href=\"%s\" rel=\"noreferrer\"%s title=\"%s\">",
	                       url, prefs->new_tab ? " target=\"_blank\"" : "", title);
	if (thumb[0] != '\0' && g_strcmp0(thumb, "#") != 0)
		g_string_append_printf(out, "<img src=\"%s\" alt=\"%s\" loading=\"lazy\">", thumb, title);
	g_string_append_printf(out, "</a><figcaption>%s</figcaption></figure>\n", title);
}

static gchar *
page_link(
	LrsQuery  *query,
	guint      page,
	gboolean   fragment
){
	g_autofree gchar *encoded = g_uri_escape_string(query->text, NULL, FALSE);
	g_autofree gchar *href = g_strdup_printf("/search?q=%s&category=%s&p=%u%s", encoded,
	                                         lrs_category_to_string(query->category), page,
	                                         fragment ? "&fragment=1" : "");

	return web_escape(href);
}

/*
 * Results a filter hid (decide's "not about the query"), behind a
 * <details> toggle so the filtering is never silent and works without
 * JavaScript. Each card carries its relevance as the reason.
 */
static void
render_hidden(
	GString            *out,
	WebApp             *app,
	LrsSearchResponse  *response,
	WebPrefs           *prefs
){
	g_autofree gchar *raw = lrs_search_response_describe_hidden(response);
	g_autofree gchar *label = NULL;
	guint i;

	if (raw == NULL || response->query->category == LRS_CATEGORY_IMAGES)
		return;
	label = web_escape(raw);
	g_string_append_printf(out, "<details class=\"hidden-results\"><summary>Show the %s</summary>", label);
	for (i = 0; i < response->hidden->len; i++)
		render_result(out, app, g_ptr_array_index(response->hidden, i), prefs, response->query->text,
		              response->query->confidential);
	g_string_append(out, "</details>\n");
}

/* The results list plus the "more" control; also the htmx fragment. */
static void
render_results_body(
	GString            *out,
	WebApp             *app,
	LrsSearchResponse  *response,
	WebPrefs           *prefs
){
	LrsQuery *query = response->query;
	gboolean images = query->category == LRS_CATEGORY_IMAGES;
	guint i;

	render_hidden(out, app, response, prefs);
	if (images)
		g_string_append(out, "<div class=\"image-grid\">");
	for (i = 0; i < response->results->len; i++) {
		if (images)
			render_image(out, g_ptr_array_index(response->results, i), prefs);
		else
			render_result(out, app, g_ptr_array_index(response->results, i), prefs, query->text,
			              response->query->confidential);
	}
	if (images)
		g_string_append(out, "</div>");

	if (response->results->len > 0 && query->page < LRS_QUERY_MAX_PAGE) {
		g_autofree gchar *next = page_link(query, query->page + 1, FALSE);
		g_autofree gchar *next_fragment = page_link(query, query->page + 1, TRUE);

		if (prefs->infinite)
			g_string_append_printf(out,
				"<div class=\"more\" id=\"more-%u\"><a href=\"%s\" hx-get=\"%s\" hx-target=\"#more-%u\" "
				"hx-swap=\"outerHTML\" hx-trigger=\"click, revealed\">"
				"<span class=\"more-label\">More results</span>"
				"<span class=\"more-loading\">Loading\xe2\x80\xa6</span></a></div>\n",
				query->page, next, next_fragment, query->page);
		else {
			g_string_append(out, "<nav class=\"pager\">");
			if (query->page > 1) {
				g_autofree gchar *prev = page_link(query, query->page - 1, FALSE);

				g_string_append_printf(out, "<a class=\"button\" href=\"%s\">\xe2\x86\x90 Previous</a>", prev);
			}
			g_string_append_printf(out, "<a class=\"button\" href=\"%s\">Next \xe2\x86\x92</a></nav>\n", next);
		}
	}
}

static gchar *
render_results_page(
	WebApp             *app,
	WebPrefs           *prefs,
	LrsSearchResponse  *response
){
	GString *out = g_string_new(NULL);
	LrsQuery *query = response->query;
	guint i;

	web_page_open(out, app, prefs, query->text);
	web_page_topbar(out, prefs, query->text, query->category);
	category_tabs(out, query->text, query->category);
	g_string_append(out, "<main class=\"page\"><section class=\"results\" id=\"results\">");
	if (lrs_search_response_all_failed(response))
		g_string_append(out, "<div class=\"notice error\">Every engine failed for this search. "
		                     "They may be rate limiting this server; see the engine list for details.</div>");
	else if (response->results->len == 0 && response->infoboxes->len == 0)
		g_string_append(out, "<div class=\"notice\">No results.</div>");
	/* what degraded this answer without failing it, e.g. the relevance
	 * filter running out of credits: a yellow notice above the results */
	for (i = 0; i < response->warnings->len; i++) {
		g_autofree gchar *warning = web_escape(g_ptr_array_index(response->warnings, i));

		g_string_append_printf(out, "<div class=\"notice warning\" role=\"status\">%s</div>", warning);
	}
	g_string_append_printf(out, "<p class=\"meta\"><span><strong>%u</strong> results</span>",
	                       response->results->len);
	{
		g_autofree gchar *raw = lrs_search_response_describe_hidden(response);
		g_autofree gchar *hidden = raw != NULL ? web_escape(raw) : NULL;

		if (hidden != NULL)
			g_string_append_printf(out, "<span class=\"hidden-count\">%s</span>", hidden);
	}
	g_string_append_printf(out, "<span>page %u</span><span>%" G_GINT64_FORMAT " ms</span></p>",
	                       query->page, response->elapsed_ms);
	render_results_body(out, app, response, prefs);
	g_string_append(out, "</section><aside>");
	web_ext_render_panels(out, app, response);
	for (i = 0; i < response->infoboxes->len; i++)
		render_infobox(out, g_ptr_array_index(response->infoboxes, i), prefs);
	render_engine_status(out, response);
	g_string_append(out, "</aside></main>\n");
	web_page_close(out);
	return g_string_free(out, FALSE);
}

typedef struct
{
	WebApp             *app;
	SoupServerMessage  *message;
	WebPrefs           *prefs;
	gboolean            fragment;
} PageJob;

static void
page_job_free(
	PageJob  *job
){
	g_object_unref(job->message);
	web_prefs_free(job->prefs);
	g_free(job);
}

static void
on_search_page(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	PageJob *job = user_data;
	g_autoptr(LrsSearchResponse) response = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *html = NULL;

	response = lrs_search_service_search_finish(LRS_SEARCH_SERVICE(source), result, &error);
	if (response == NULL) {
		html = web_render_error_page(job->app, job->prefs, "Search failed", error->message);
		web_finish_message(job->message, web_status_for_error(error), "text/html; charset=utf-8",
		                   html, strlen(html));
		page_job_free(job);
		return;
	}
	if (response->redirect != NULL && lrs_url_is_http(response->redirect)) {
		soup_server_message_set_redirect(job->message, 303, response->redirect);
		soup_server_message_unpause(job->message);
		page_job_free(job);
		return;
	}
	if (job->fragment) {
		g_autoptr(GString) out = g_string_new(NULL);

		render_results_body(out, job->app, response, job->prefs);
		html = g_string_free(g_steal_pointer(&out), FALSE);
	} else {
		html = render_results_page(job->app, job->prefs, response);
	}
	web_finish_message(job->message, 200, "text/html; charset=utf-8", html, strlen(html));
	page_job_free(job);
}

static HtmxResponse *
handle_search(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	const gchar *format = htmx_request_get_query_param(request, "format");
	const gchar *q = htmx_request_get_query_param(request, "q");
	g_autoptr(WebPrefs) prefs = NULL;
	g_autoptr(LrsQuery) query = NULL;
	g_autoptr(LrsLens) lens = NULL;
	g_autoptr(GError) error = NULL;
	PageJob *job;

	(void)params;
	/* SearXNG-compatible machine output on the same path */
	if (format != NULL && format[0] != '\0' && g_strcmp0(format, "html") != 0) {
		if (!lrs_config_get_bool(web_app_config(app), "api.searxng_compat") ||
		    !lrs_config_get_bool(web_app_config(app), "api.enabled"))
			return web_json_error(403, "forbidden", "the SearXNG-compatible API is disabled");
		return web_api_searxng_search(app, request);
	}
	if (q == NULL || q[strspn(q, " \t\r\n")] == '\0') {
		HtmxResponse *response = htmx_response_new();

		htmx_response_set_status(response, 303);
		htmx_response_add_header(response, "Location", "/");
		return response;
	}

	/* LQL typed in the search box runs on the query page */
	{
		HtmxResponse *redirect = web_query_redirect(app, q);

		if (redirect != NULL)
			return redirect;
	}

	prefs = web_prefs_from_request(app, request);
	query = web_query_from_request(app, request, prefs, TRUE, &error);
	if (query == NULL) {
		g_autofree gchar *html = web_render_error_page(app, prefs, "Invalid search", error->message);
		g_autoptr(GString) out = g_string_new(html);

		return web_html_response(out, 400);
	}
	lens = web_lens_for(app, prefs);
	job = g_new0(PageJob, 1);
	job->app = app;
	job->message = g_object_ref(htmx_request_get_message(request));
	job->prefs = g_steal_pointer(&prefs);
	job->fragment = g_strcmp0(htmx_request_get_query_param(request, "fragment"), "1") == 0;
	soup_server_message_pause(job->message);
	lrs_search_service_search_async(app->service, query, lens, NULL, on_search_page, job);
	return htmx_response_new_streaming();
}

/* ------------------------------------------------------------------------ */
/* Autocomplete (HTML list for the htmx search box)                         */
/* ------------------------------------------------------------------------ */

static void
on_suggestions(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	SoupServerMessage *message = user_data;
	g_autoptr(GPtrArray) items = NULL;
	g_autoptr(GString) out = g_string_new(NULL);
	guint i;

	items = lrs_context_autocomplete_finish(LRS_CONTEXT(source), result, NULL);
	for (i = 0; items != NULL && i < items->len && i < 8; i++) {
		g_autofree gchar *encoded = g_uri_escape_string(g_ptr_array_index(items, i), NULL, FALSE);
		g_autofree gchar *href = g_strconcat("/search?q=", encoded, NULL);
		g_autofree gchar *href_escaped = web_escape(href);
		g_autofree gchar *text = web_escape(g_ptr_array_index(items, i));

		g_string_append_printf(out, "<li role=\"option\"><a href=\"%s\">%s</a></li>", href_escaped, text);
	}
	web_finish_message(message, 200, "text/html; charset=utf-8", out->str, out->len);
	g_object_unref(message);
}

static HtmxResponse *
handle_autocomplete(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	const gchar *q = htmx_request_get_query_param(request, "q");
	SoupServerMessage *message = htmx_request_get_message(request);

	(void)params;
	/* LQL is completed by /query/assist, never sent to a suggestion service */
	if (q == NULL || strlen(q) < 2 ||
	    lrs_lql_detect(lrs_context_get_lql_environment(app->context), q, NULL)) {
		HtmxResponse *response = htmx_response_new_with_content("");

		htmx_response_set_content_type(response, "text/html; charset=utf-8");
		return response;
	}
	soup_server_message_pause(message);
	lrs_context_autocomplete_async(app->context, q, NULL, on_suggestions, g_object_ref(message));
	return htmx_response_new_streaming();
}

/* ------------------------------------------------------------------------ */
/* Settings                                                                 */
/* ------------------------------------------------------------------------ */

/* the CSRF token: 24 bytes from the kernel's CSPRNG, 48 hex digits */
static gchar *
random_token(void)
{
	return lrs_random_token(24);
}

static gchar *
cookie_header(
	WebApp              *app,
	const gchar         *name,
	const gchar         *value,
	gint64               max_age,
	HtmxCookieSameSite   same_site
){
	g_autoptr(HtmxCookie) cookie = htmx_cookie_new(name, value);

	htmx_cookie_set_path(cookie, "/");
	htmx_cookie_set_max_age(cookie, max_age);
	htmx_cookie_set_http_only(cookie, TRUE);
	htmx_cookie_set_same_site(cookie, same_site);
	htmx_cookie_set_secure(cookie, lrs_config_get_bool(web_app_config(app), "server.public"));
	return htmx_cookie_to_set_cookie(cookie);
}

/* Constant-time comparison so the token cannot be guessed byte by byte. */
static gboolean
tokens_equal(
	const gchar  *a,
	const gchar  *b
){
	gsize la;
	gsize i;
	guint8 diff;

	if (a == NULL || b == NULL)
		return FALSE;
	la = strlen(a);
	if (la != strlen(b) || la == 0)
		return FALSE;
	diff = 0;
	for (i = 0; i < la; i++)
		diff |= (guint8)(a[i] ^ b[i]);
	return diff == 0;
}

static void
option(
	GString      *out,
	const gchar  *value,
	const gchar  *label,
	gboolean      selected
){
	g_autofree gchar *v = web_escape(value);
	g_autofree gchar *l = web_escape(label);

	g_string_append_printf(out, "<option value=\"%s\"%s>%s</option>", v, selected ? " selected" : "", l);
}

static void
checkbox(
	GString      *out,
	const gchar  *name,
	const gchar  *label,
	gboolean      checked
){
	g_autofree gchar *n = web_escape(name);
	g_autofree gchar *l = web_escape(label);

	g_string_append_printf(out, "<label><input type=\"checkbox\" name=\"%s\" value=\"1\"%s> %s</label>",
	                       n, checked ? " checked" : "", l);
}

static HtmxResponse *
handle_settings(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	static const gchar * const accents[] = {
		"rosewater", "flamingo", "pink", "mauve", "red", "maroon", "peach", "yellow",
		"green", "teal", "sky", "sapphire", "blue", "lavender", NULL
	};
	WebApp *app = user_data;
	g_autoptr(WebPrefs) prefs = web_prefs_from_request(app, request);
	g_autoptr(GString) out = g_string_new(NULL);
	g_autoptr(GPtrArray) themes = web_theme_names(app);
	g_autoptr(GPtrArray) engines = lrs_context_list_engines(app->context);
	g_autofree gchar *csrf = NULL;
	g_autofree gchar *blocked = g_strjoinv("\n", prefs->blocked);
	g_autofree gchar *blocked_escaped = web_escape(blocked);
	g_autofree gchar *language = web_escape(prefs->language != NULL ? prefs->language : "");
	const gchar *existing = web_cookie(request, CSRF_COOKIE);
	HtmxResponse *response;
	guint i;
	guint c;

	(void)params;
	csrf = existing != NULL && strlen(existing) == 48 ? g_strdup(existing) : random_token();

	web_page_open(out, app, prefs, "Settings");
	web_page_topbar(out, prefs, NULL, prefs->category);
	g_string_append(out, "<main class=\"settings\"><h1>Settings</h1>");
	if (g_strcmp0(htmx_request_get_query_param(request, "saved"), "1") == 0)
		g_string_append(out, "<div class=\"notice\">Saved. Preferences live in a cookie on this "
		                     "browser only.</div>");
	g_string_append_printf(out, "<form method=\"post\" action=\"/settings\">"
	                       "<input type=\"hidden\" name=\"csrf\" value=\"%s\">", csrf);

	/* appearance */
	g_string_append(out, "<fieldset><legend>Appearance</legend><label for=\"theme\">Theme</label>"
	                     "<select id=\"theme\" name=\"theme\">");
	for (i = 0; i < themes->len; i++) {
		const gchar *name = g_ptr_array_index(themes, i);

		option(out, name, name, g_strcmp0(name, prefs->theme) == 0);
	}
	g_string_append(out, "</select><label for=\"accent\">Accent</label><select id=\"accent\" name=\"accent\">");
	for (i = 0; accents[i] != NULL; i++)
		option(out, accents[i], accents[i], g_strcmp0(accents[i], prefs->accent) == 0);
	g_string_append(out, "</select><p class=\"help\">Changes preview immediately; save to keep them.</p>"
	                     "</fieldset>");

	/* search */
	g_string_append(out, "<fieldset><legend>Search</legend><label for=\"cat\">Default category</label>"
	                     "<select id=\"cat\" name=\"cat\">");
	for (i = 0; i < G_N_ELEMENTS(tabs); i++)
		option(out, lrs_category_to_string(tabs[i].category), tabs[i].label,
		       tabs[i].category == prefs->category);
	g_string_append(out, "</select><label for=\"safe\">Safe search</label><select id=\"safe\" name=\"safe\">");
	option(out, "off", "Off", prefs->safesearch == LRS_SAFESEARCH_OFF);
	option(out, "moderate", "Moderate", prefs->safesearch == LRS_SAFESEARCH_MODERATE);
	option(out, "strict", "Strict", prefs->safesearch == LRS_SAFESEARCH_STRICT);
	g_string_append_printf(out, "</select><label for=\"lang\">Language (e.g. en-US; empty for the "
	                       "instance default)</label><input id=\"lang\" type=\"text\" name=\"lang\" "
	                       "value=\"%s\" maxlength=\"16\"><div class=\"checks\">", language);
	checkbox(out, "tab", "Open results in a new tab", prefs->new_tab);
	checkbox(out, "inf", "Load more results while scrolling", prefs->infinite);
	checkbox(out, "ac", "Search suggestions", prefs->autocomplete);
	checkbox(out, "arc", "Archive links on results (Wayback Machine, archive.today)", prefs->archive_links);
	if (!lrs_config_get_bool(web_app_config(app), "server.public"))
		checkbox(out, "px", "Load images through this server", prefs->image_proxy);
	g_string_append(out, "</div></fieldset>");

	/* engines, grouped by category */
	g_string_append(out, "<fieldset><legend>Engines</legend>"
	                     "<input type=\"hidden\" name=\"engines_present\" value=\"1\">");
	for (c = 0; c < G_N_ELEMENTS(tabs); c++) {
		g_string_append_printf(out, "<p class=\"help\">%s</p><div class=\"checks\">", tabs[c].label);
		for (i = 0; i < engines->len; i++) {
			LrsEngine *engine = g_ptr_array_index(engines, i);
			const gchar *id = lrs_engine_get_id(engine);
			g_autofree gchar *field = NULL;

			if (!lrs_engine_supports_category(engine, tabs[c].category) ||
			    !lrs_engine_get_enabled(engine))
				continue;
			field = g_strconcat("engine_", id, NULL);
			checkbox(out, field, lrs_engine_get_name(engine),
			         !g_strv_contains((const gchar * const *)prefs->disabled_engines, id));
		}
		g_string_append(out, "</div>");
	}
	g_string_append(out, "</fieldset>");

	/* lens */
	g_string_append_printf(out, "<fieldset><legend>Blocked sites</legend>"
	                       "<label for=\"block\">One domain per line; subdomains are included</label>"
	                       "<textarea id=\"block\" name=\"block\" rows=\"5\">%s</textarea></fieldset>",
	                       blocked_escaped);
	g_string_append(out, "<button class=\"button primary\" type=\"submit\">Save</button> "
	                     "<a class=\"button\" href=\"/\">Cancel</a></form></main>\n");
	web_page_close(out);

	response = web_html_response(out, 200);
	if (existing == NULL || g_strcmp0(existing, csrf) != 0) {
		g_autofree gchar *header = cookie_header(app, CSRF_COOKIE, csrf, 86400 * 7,
		                                         HTMX_COOKIE_SAME_SITE_STRICT);

		htmx_response_append_header(response, "Set-Cookie", header);
	}
	return response;
}

/**
 * web_origin_allowed:
 * @app: the application
 * @request: a request that changes state
 *
 * Same-origin check for writes: an Origin header, when the browser sent
 * one, must name this instance's host ("null" never does). Requests
 * without an Origin (curl, old browsers) pass; the Host check in
 * web-app.c has already refused names we do not answer to.
 *
 * Returns: %TRUE when the request may come from this site
 */
gboolean
web_origin_allowed(
	WebApp       *app,
	HtmxRequest  *request
){
	SoupMessageHeaders *headers = soup_server_message_get_request_headers(htmx_request_get_message(request));
	const gchar *origin = soup_message_headers_get_one(headers, "Origin");
	g_autofree gchar *base = NULL;
	g_autofree gchar *origin_host = NULL;
	g_autofree gchar *base_host = NULL;

	if (origin == NULL)
		return TRUE;
	base = web_base_url(app, request);
	origin_host = lrs_url_get_host(origin);
	base_host = lrs_url_get_host(base);
	return origin_host != NULL && g_strcmp0(origin_host, base_host) == 0;
}

/**
 * web_csrf_token:
 * @app: the application
 * @request: the request rendering a form
 * @out_set_cookie: (out) (transfer full) (nullable): a Set-Cookie header
 *   to send with the page, or %NULL when the visitor's cookie is current
 *
 * The CSRF token for a form that POSTs back here: the visitor's
 * "lrs_csrf" cookie when it holds one, else a new random token (and the
 * cookie that carries it, SameSite=Strict, HttpOnly). Put it in a hidden
 * "csrf" field and check the POST with web_form_trusted().
 *
 * Returns: (transfer full): the token, 48 hex digits
 */
gchar *
web_csrf_token(
	WebApp       *app,
	HtmxRequest  *request,
	gchar       **out_set_cookie
){
	const gchar *existing = web_cookie(request, CSRF_COOKIE);

	*out_set_cookie = NULL;
	if (existing != NULL && strlen(existing) == 48)
		return g_strdup(existing);
	{
		gchar *csrf = random_token();

		*out_set_cookie = cookie_header(app, CSRF_COOKIE, csrf, 86400 * 7, HTMX_COOKIE_SAME_SITE_STRICT);
		return csrf;
	}
}

/**
 * web_form_trusted:
 * @app: the application
 * @request: a POST from one of our forms
 *
 * Returns: whether the POST carries the visitor's CSRF token (the "csrf"
 *   field equals the "lrs_csrf" cookie) and, when the browser sent an
 *   Origin, comes from this site
 */
gboolean
web_form_trusted(
	WebApp       *app,
	HtmxRequest  *request
){
	return tokens_equal(htmx_request_get_form_value(request, "csrf"), web_cookie(request, CSRF_COOKIE)) &&
	       web_origin_allowed(app, request);
}

static HtmxResponse *
handle_settings_save(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	g_autoptr(WebPrefs) prefs = web_prefs_from_request(app, request);
	g_autoptr(GPtrArray) engines = NULL;
	g_autoptr(GPtrArray) off = NULL;
	g_autofree gchar *value = NULL;
	g_autofree gchar *header = NULL;
	const gchar *v;
	HtmxResponse *response;
	guint i;

	(void)params;
	if (!tokens_equal(htmx_request_get_form_value(request, "csrf"), web_cookie(request, CSRF_COOKIE)) ||
	    !web_origin_allowed(app, request)) {
		g_autofree gchar *html = web_render_error_page(app, prefs, "Not saved",
			"The form expired or came from another site. Reload the settings page and try again.");
		g_autoptr(GString) out = g_string_new(html);

		return web_html_response(out, 403);
	}

	if ((v = htmx_request_get_form_value(request, "theme")) != NULL && web_theme_exists(app, v)) {
		g_free(prefs->theme);
		prefs->theme = g_strdup(v);
	}
	/* the accent is validated again whenever the cookie is read back */
	if ((v = htmx_request_get_form_value(request, "accent")) != NULL && strlen(v) <= 16) {
		g_free(prefs->accent);
		prefs->accent = g_strdup(v);
	}
	if ((v = htmx_request_get_form_value(request, "cat")) != NULL)
		(void)lrs_category_from_string(v, &prefs->category);
	if ((v = htmx_request_get_form_value(request, "safe")) != NULL)
		(void)lrs_safesearch_from_string(v, &prefs->safesearch);
	g_free(prefs->language);
	v = htmx_request_get_form_value(request, "lang");
	prefs->language = v != NULL && v[0] != '\0' ? g_strstrip(g_strdup(v)) : NULL;
	prefs->new_tab = htmx_request_get_form_value(request, "tab") != NULL;
	prefs->infinite = htmx_request_get_form_value(request, "inf") != NULL;
	prefs->autocomplete = htmx_request_get_form_value(request, "ac") != NULL;
	prefs->image_proxy = htmx_request_get_form_value(request, "px") != NULL;
	prefs->archive_links = htmx_request_get_form_value(request, "arc") != NULL;

	if (htmx_request_get_form_value(request, "engines_present") != NULL) {
		engines = lrs_context_list_engines(app->context);
		off = g_ptr_array_new_with_free_func(g_free);
		for (i = 0; i < engines->len; i++) {
			LrsEngine *engine = g_ptr_array_index(engines, i);
			g_autofree gchar *field = g_strconcat("engine_", lrs_engine_get_id(engine), NULL);

			if (lrs_engine_get_enabled(engine) && htmx_request_get_form_value(request, field) == NULL)
				g_ptr_array_add(off, g_strdup(lrs_engine_get_id(engine)));
		}
		g_ptr_array_add(off, NULL);
		g_strfreev(prefs->disabled_engines);
		prefs->disabled_engines = (gchar **)g_ptr_array_free(g_steal_pointer(&off), FALSE);
	}
	{
		v = htmx_request_get_form_value(request, "block");
		g_strfreev(prefs->blocked);
		prefs->blocked = NULL;
		if (v != NULL) {
			g_auto(GStrv) lines = g_strsplit_set(v, "\n\r, ", -1);
			GPtrArray *list = g_ptr_array_new();

			for (i = 0; lines[i] != NULL && list->len < 64; i++) {
				gchar *domain = lrs_lens_normalize_domain(lines[i]);

				if (domain != NULL)
					g_ptr_array_add(list, domain);
			}
			g_ptr_array_add(list, NULL);
			prefs->blocked = (gchar **)g_ptr_array_free(list, FALSE);
		} else {
			prefs->blocked = g_new0(gchar *, 1);
		}
	}

	value = web_prefs_to_cookie_value(prefs);
	header = cookie_header(app, "lrs_prefs", value, 86400 * 365, HTMX_COOKIE_SAME_SITE_LAX);
	response = htmx_response_new();
	htmx_response_set_status(response, 303);
	htmx_response_add_header(response, "Location", "/settings?saved=1");
	htmx_response_append_header(response, "Set-Cookie", header);
	return response;
}

/* ------------------------------------------------------------------------ */
/* OpenSearch                                                               */
/* ------------------------------------------------------------------------ */

static HtmxResponse *
handle_opensearch(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	g_autofree gchar *base = web_base_url(app, request);
	g_autofree gchar *base_escaped = web_escape(base);
	g_autofree gchar *title = web_escape(lrs_config_get_string(web_app_config(app), "ui.title"));
	g_autofree gchar *xml = NULL;
	HtmxResponse *response;

	(void)params;
	xml = g_strdup_printf(
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		"<OpenSearchDescription xmlns=\"http://a9.com/-/spec/opensearch/1.1/\" "
		"xmlns:moz=\"http://www.mozilla.org/2006/browser/search/\">\n"
		"  <ShortName>%s</ShortName>\n"
		"  <Description>Private metasearch</Description>\n"
		"  <InputEncoding>UTF-8</InputEncoding>\n"
		"  <Image type=\"image/svg+xml\">%s/favicon.svg</Image>\n"
		"  <Url type=\"text/html\" method=\"get\" template=\"%s/search?q={searchTerms}\"/>\n"
		"  <Url type=\"application/x-suggestions+json\" template=\"%s/api/v1/autocomplete?q={searchTerms}\"/>\n"
		"  <moz:SearchForm>%s/</moz:SearchForm>\n"
		"</OpenSearchDescription>\n",
		title, base_escaped, base_escaped, base_escaped, base_escaped);
	response = htmx_response_new_with_content(xml);
	htmx_response_set_content_type(response, "application/opensearchdescription+xml; charset=utf-8");
	return response;
}

/**
 * web_pages_register:
 * @app: the application
 * @router: the router
 *
 * Registers the HTML pages.
 */
void
web_pages_register(
	WebApp      *app,
	HtmxRouter  *router
){
	htmx_router_get(router, "/", handle_home, app);
	htmx_router_get(router, "/search", handle_search, app);
	htmx_router_post(router, "/search", handle_search, app);
	htmx_router_get(router, "/autocomplete", handle_autocomplete, app);
	htmx_router_get(router, "/settings", handle_settings, app);
	htmx_router_post(router, "/settings", handle_settings_save, app);
	htmx_router_get(router, "/opensearch.xml", handle_opensearch, app);
}
