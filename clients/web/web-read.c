/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* web-read.c - the reader view (/read) and its API (/api/v1/read) */

#include "web-app.h"

#include <string.h>

/*
 * GET /read?url=URL[&fresh=1]
 *     The page as libresearch's reader renders it (lrs_reader_render_html):
 *     the same layout and theme for every site, images through /proxy, links
 *     to pages the reader can show leading back to /read, no script or
 *     style from the site. Without url, a form asks for one.
 *
 * GET /api/v1/read?url=URL[&format=json|org|text|html][&fresh=1]
 *     The page_content record (json, the default), or it rendered as org,
 *     plain text or the reader's HTML fragment.
 *
 * Both read any page (LRS_READER_FLAG_ANY_PAGE): site adapters first, the
 * generic one otherwise. They count against the query rate limit, and a
 * public instance answers only with reader.allow_public.
 */

typedef enum
{
	READ_FORMAT_PAGE,
	READ_FORMAT_JSON,
	READ_FORMAT_ORG,
	READ_FORMAT_TEXT,
	READ_FORMAT_HTML
} ReadFormat;

typedef struct
{
	WebApp             *app;
	WebPrefs           *prefs;
	SoupServerMessage  *message;
	ReadFormat          format;
	gchar              *url;
} ReadJob;

static void
read_job_free(
	ReadJob  *job
){
	g_object_unref(job->message);
	g_clear_pointer(&job->prefs, web_prefs_free);
	g_free(job->url);
	g_free(job);
}

/* What the URL functions of one rendering need. */
typedef struct
{
	WebApp          *app;
	const WebPrefs  *prefs;
	gchar           *site;   /* the host whose pages all open in the reader, or NULL */
} ReaderView;

/* Images in the reader go through /proxy when the visitor wants that
 * (ui.image_proxy); the renderer escapes what this returns. */
static gchar *
reader_image_url(
	const gchar  *url,
	gpointer      user_data
){
	ReaderView *view = user_data;
	g_autofree gchar *encoded = NULL;

	if (!lrs_url_is_http(url))
		return NULL;
	if (!view->prefs->image_proxy)
		return g_strdup(url);
	encoded = g_uri_escape_string(url, NULL, FALSE);
	return g_strconcat("/proxy?url=", encoded, NULL);
}

/*
 * Links in the reader stay in the reader when it can show where they lead:
 * any page a site adapter knows, and, on a site without one, the site's
 * other pages. The rest (a wiki's talk pages, a repository's files, other
 * sites) lead to the original.
 */
static gchar *
reader_link_url(
	const gchar  *url,
	gpointer      user_data
){
	ReaderView *view = user_data;
	g_autofree gchar *host = NULL;

	if (!lrs_reader_can_read(web_app_config(view->app), url)) {
		host = view->site != NULL ? lrs_url_get_host(url) : NULL;
		if (host == NULL || g_ascii_strcasecmp(host, view->site) != 0)
			return NULL;
	}
	return web_reader_href(url);
}

/**
 * web_reader_href:
 * @url: a page
 *
 * Returns: (transfer full): the reader view's address for @url; its
 *   fragment is dropped, as the view has no such anchors. Escape it like
 *   any attribute
 */
gchar *
web_reader_href(
	const gchar  *url
){
	g_autofree gchar *page = g_strndup(url, strcspn(url, "#"));
	g_autofree gchar *encoded = g_uri_escape_string(page, NULL, FALSE);

	return g_strconcat("/read?url=", encoded, NULL);
}

/**
 * web_reader_html:
 * @app: the application
 * @prefs: the visitor's preferences
 * @page: a page_content record
 *
 * Returns: (transfer full): @page as the reader view shows it: images
 *   through /proxy, links to pages the reader can show leading to /read
 */
gchar *
web_reader_html(
	WebApp          *app,
	const WebPrefs  *prefs,
	JsonNode        *page
){
	JsonObject *o = json_node_get_object(page);
	const gchar *adapter = json_object_get_string_member_with_default(o, "adapter", "");
	const gchar *url = json_object_get_string_member_with_default(o, "url", "");
	ReaderView view = { NULL, NULL, NULL };
	gchar *html;

	view.app = app;
	view.prefs = prefs;
	if (strcmp(adapter, "generic") == 0 || strcmp(adapter, "recipe") == 0)
		view.site = lrs_url_get_host(url);
	html = lrs_reader_render_html_full(page, reader_image_url, reader_link_url, &view);
	g_free(view.site);
	return html;
}

/* The URL form, prefilled with @url. */
static void
render_form(
	GString      *out,
	const gchar  *url
){
	g_autofree gchar *value = web_escape(url != NULL ? url : "");

	g_string_append_printf(out,
		"<form class=\"reader-form\" method=\"get\" action=\"/read\">"
		"<label for=\"reader-url\">Read a page in libresearch's reader view</label>"
		"<div class=\"reader-form-row\"><input id=\"reader-url\" type=\"url\" name=\"url\" required "
		"placeholder=\"https://en.wikipedia.org/wiki/Beef_tallow\" value=\"%s\">"
		"<button type=\"submit\">Read</button></div></form>\n", value);
}

static void
on_page_read(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	ReadJob *job = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) page = lrs_reader_read_finish(LRS_CONTEXT(source), result, &error);
	g_autoptr(GString) out = g_string_new(NULL);
	g_autofree gchar *body = NULL;
	const gchar *title;

	/* the API: the record, or one of its renderings */
	if (job->format != READ_FORMAT_PAGE) {
		const gchar *type = "application/json; charset=utf-8";

		if (page == NULL) {
			g_autoptr(JsonBuilder) b = json_builder_new();
			g_autoptr(JsonNode) node = NULL;

			json_builder_begin_object(b);
			json_builder_set_member_name(b, "error");
			json_builder_begin_object(b);
			json_builder_set_member_name(b, "code");
			json_builder_add_string_value(b, "read_failed");
			json_builder_set_member_name(b, "message");
			json_builder_add_string_value(b, error->message);
			json_builder_end_object(b);
			json_builder_end_object(b);
			node = json_builder_get_root(b);
			body = lrs_json_to_string(node, FALSE);
			web_finish_message(job->message, web_status_for_error(error), type, body, strlen(body));
			read_job_free(job);
			return;
		}
		switch (job->format) {
		case READ_FORMAT_ORG:
			body = lrs_reader_render_org(page);
			type = "text/org; charset=utf-8";
			break;
		case READ_FORMAT_TEXT:
			body = lrs_reader_render_text(page);
			type = "text/plain; charset=utf-8";
			break;
		case READ_FORMAT_HTML:
			body = web_reader_html(job->app, job->prefs, page);
			type = "text/html; charset=utf-8";
			break;
		case READ_FORMAT_JSON:
		case READ_FORMAT_PAGE:
		default:
			body = lrs_json_to_string(page, TRUE);
			break;
		}
		web_finish_message(job->message, 200, type, body, strlen(body));
		read_job_free(job);
		return;
	}

	/* the reader view */
	title = page != NULL &&
	        json_object_has_member(json_node_get_object(page), "title") &&
	        !json_object_get_null_member(json_node_get_object(page), "title")
		? json_object_get_string_member(json_node_get_object(page), "title") : "Reader";
	web_page_open(out, job->app, job->prefs, title);
	web_page_topbar(out, job->prefs, NULL, job->prefs->category);
	g_string_append(out, "<main class=\"page reader-page\">\n");
	if (page != NULL) {
		g_autofree gchar *html = web_reader_html(job->app, job->prefs, page);
		g_autofree gchar *original = web_safe_url(job->url);

		/* copies the original's address, to share the page itself rather
		 * than this instance's view; app.js shows the button, as it does
		 * nothing without it (the footer links the original) */
		g_string_append_printf(out, "<div class=\"reader-tools\"><button type=\"button\" class=\"button\" data-copy=\"%s\" "
		                       "title=\"Copy the address of the original page\" aria-live=\"polite\" hidden>"
		                       "Copy link</button></div>\n", original);
		g_string_append(out, html);
	} else {
		g_autofree gchar *message = web_escape(error->message);
		g_autofree gchar *href = web_safe_url(job->url);

		render_form(out, job->url);
		g_string_append_printf(out, "<div class=\"notice\"><strong>This page could not be read.</strong><br>%s"
		                       "<br><a href=\"%s\" rel=\"noreferrer\">Open the original</a></div>\n", message, href);
	}
	g_string_append(out, "</main>\n");
	web_page_close(out);
	web_finish_message(job->message, page != NULL ? 200 : web_status_for_error(error),
	                   "text/html; charset=utf-8", out->str, out->len);
	read_job_free(job);
}

/* Starts reading for /read or /api/v1/read; the response is streamed. */
static HtmxResponse *
start_read(
	WebApp       *app,
	HtmxRequest  *request,
	ReadFormat    format
){
	const gchar *url = htmx_request_get_query_param(request, "url");
	const gchar *fresh = htmx_request_get_query_param(request, "fresh");
	LrsReaderFlags flags = LRS_READER_FLAG_ANY_PAGE;
	ReadJob *job;

	if (g_strcmp0(fresh, "1") == 0 || g_strcmp0(fresh, "true") == 0)
		flags |= LRS_READER_FLAG_NO_CACHE;
	job = g_new0(ReadJob, 1);
	job->app = app;
	job->prefs = web_prefs_from_request(app, request);
	job->message = g_object_ref(htmx_request_get_message(request));
	job->format = format;
	job->url = g_strdup(url);
	soup_server_message_pause(job->message);
	lrs_reader_read_async(app->context, url, flags, NULL, on_page_read, job);
	return htmx_response_new_streaming();
}

static HtmxResponse *
handle_read_page(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	const gchar *url = htmx_request_get_query_param(request, "url");
	g_autoptr(WebPrefs) prefs = NULL;
	g_autoptr(GString) out = NULL;

	(void)params;
	if (url != NULL && url[0] != '\0')
		return start_read(app, request, READ_FORMAT_PAGE);

	/* no page yet: the form, and what the reader knows */
	prefs = web_prefs_from_request(app, request);
	out = g_string_new(NULL);
	web_page_open(out, app, prefs, "Reader");
	web_page_topbar(out, prefs, NULL, prefs->category);
	g_string_append(out, "<main class=\"page reader-page\">\n");
	render_form(out, NULL);
	g_string_append(out, "<section class=\"reader-help\"><h2>Sites the reader knows</h2><ul>");
	{
		g_autoptr(GPtrArray) ids = lrs_reader_list_adapters();
		guint i;

		for (i = 0; i < ids->len; i++) {
			g_autofree gchar *id = web_escape(g_ptr_array_index(ids, i));
			g_autofree gchar *about = web_escape(lrs_reader_adapter_describe(g_ptr_array_index(ids, i)));

			g_string_append_printf(out, "<li><strong>%s</strong>: %s</li>", id, about);
		}
	}
	g_string_append(out, "</ul><p>Results from these sites carry a <em>Reader</em> link. In LQL the "
	                     "same records are the <code>page_content</code> column of <code>search</code> rows "
	                     "and the rows of <code>read \"url\"</code>.</p></section></main>\n");
	web_page_close(out);
	return web_html_response(out, 200);
}

static HtmxResponse *
handle_api_read(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	const gchar *url = htmx_request_get_query_param(request, "url");
	const gchar *format = htmx_request_get_query_param(request, "format");
	ReadFormat f = READ_FORMAT_JSON;

	(void)params;
	if (url == NULL || url[0] == '\0')
		return web_json_error(400, "invalid_argument", "missing query parameter 'url'");
	if (format != NULL && format[0] != '\0') {
		if (strcmp(format, "json") == 0)
			f = READ_FORMAT_JSON;
		else if (strcmp(format, "org") == 0)
			f = READ_FORMAT_ORG;
		else if (strcmp(format, "text") == 0)
			f = READ_FORMAT_TEXT;
		else if (strcmp(format, "html") == 0)
			f = READ_FORMAT_HTML;
		else
			return web_json_error(400, "invalid_argument", "format must be json, org, text or html");
	}
	return start_read(app, request, f);
}

/**
 * web_read_register:
 * @app: the application
 * @router: the router
 *
 * Registers /read and /api/v1/read.
 */
void
web_read_register(
	WebApp      *app,
	HtmxRouter  *router
){
	htmx_router_get(router, "/api/v1/read", handle_api_read, app);
	htmx_router_get(router, "/read", handle_read_page, app);
}
