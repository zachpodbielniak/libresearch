/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* web-saved.c - saved LQL queries: the /saved page, their feeds and the API */

#include "web-app.h"

#include <string.h>

/*
 * Saved queries (lrs-saved.c) over HTTP:
 *
 *   GET  /saved                  the list, and a form to save one
 *                                (?q= fills it in, ?edit=NAME edits one)
 *   POST /saved                  save: name, q, description, replace=1
 *   POST /saved/:name/delete     remove one
 *   GET  /feeds/:name?key=KEY    the query's RSS feed: it runs the query,
 *                                records the rows it has not seen before
 *                                and answers RSS 2.0
 *   GET  /api/v1/saved           {schema, queries: [...]} with feed URLs
 *   POST /api/v1/saved           name, q[, description][, replace]: 201
 *   GET  /api/v1/saved/:name     one query
 *   DELETE /api/v1/saved/:name   remove it
 *
 * A feed is protected by its key alone, because feed readers cannot send
 * a bearer token or a cookie: anyone with the URL can read it, so it is
 * shown only on /saved and by the API. A wrong key and an unknown name
 * get the same 404. The page's forms carry the settings page's CSRF
 * token; the API is behind the usual API gate (api.tokens) and refuses
 * cross-site browser requests.
 *
 * Everything here is off when saved.enabled or lql.enabled is false, and
 * on a server.public instance unless saved.allow_public: one file shared
 * by every visitor would let each of them read and change the others'
 * queries.
 */

/**
 * web_saved_available:
 * @app: the application
 *
 * Returns: whether saved queries are served (saved.enabled, lql.enabled,
 *   and not server.public unless saved.allow_public)
 */
gboolean
web_saved_available(
	WebApp  *app
){
	LrsConfig *config = web_app_config(app);

	return lrs_config_get_bool(config, "saved.enabled") && lrs_config_get_bool(config, "lql.enabled") &&
	       (!lrs_config_get_bool(config, "server.public") || lrs_config_get_bool(config, "saved.allow_public"));
}

static gchar *
saved_path(
	WebApp  *app
){
	return lrs_saved_default_path(web_app_config(app));
}

/* The feed's absolute URL, with the key. */
static gchar *
feed_url(
	WebApp               *app,
	HtmxRequest          *request,
	const LrsSavedQuery  *query
){
	g_autofree gchar *base = web_base_url(app, request);

	return g_strdup_printf("%s/feeds/%s?key=%s", base, query->name, query->key);
}

/*
 * A write from another site: the browser says so (Sec-Fetch-Site), or its
 * Origin names another host. The API writes take no CSRF token, so both
 * are checked.
 */
static gboolean
cross_site(
	WebApp       *app,
	HtmxRequest  *request
){
	SoupMessageHeaders *headers = soup_server_message_get_request_headers(htmx_request_get_message(request));

	return g_strcmp0(soup_message_headers_get_one(headers, "Sec-Fetch-Site"), "cross-site") == 0 ||
	       !web_origin_allowed(app, request);
}

/* A 303 to @location. */
static HtmxResponse *
see_other(
	const gchar  *location
){
	HtmxResponse *response = htmx_response_new();

	htmx_response_set_status(response, 303);
	htmx_response_add_header(response, "Location", location);
	return response;
}

/* ------------------------------------------------------------------------ */
/* The /saved page                                                          */
/* ------------------------------------------------------------------------ */

/* What the form shows: the values to fill in and a problem to report. */
typedef struct
{
	const gchar  *name;
	const gchar  *query;
	const gchar  *description;
	gboolean      replace;
	const gchar  *error;      /* the last save's failure, or NULL */
} SavedForm;

/* One saved query: its name, note, highlighted text and links. */
static void
render_entry(
	GString              *out,
	WebApp               *app,
	HtmxRequest          *request,
	const LrsSavedQuery  *query,
	const gchar          *csrf
){
	g_autofree gchar *name = web_escape(query->name);
	g_autofree gchar *highlighted = web_lql_highlight_html(app, query->query);
	g_autofree gchar *escaped_q = g_uri_escape_string(query->query, NULL, FALSE);
	g_autofree gchar *run = g_strdup_printf("/query?q=%s", escaped_q);
	g_autofree gchar *run_html = web_escape(run);
	g_autofree gchar *feed = feed_url(app, request, query);
	g_autofree gchar *feed_html = web_escape(feed);
	g_autoptr(GDateTime) updated_dt = g_date_time_new_from_unix_utc(query->updated / G_USEC_PER_SEC);
	g_autofree gchar *updated = updated_dt != NULL ? g_date_time_format(updated_dt, "%Y-%m-%d %H:%M UTC")
	                                               : g_strdup("?");
	g_autofree gchar *updated_html = web_escape(updated);
	guint seen = g_hash_table_size(query->seen);

	g_string_append_printf(out, "<article class=\"saved-query\" id=\"saved-%s\"><h3>%s</h3>", name, name);
	if (query->description != NULL) {
		g_autofree gchar *description = web_escape(query->description);

		g_string_append_printf(out, "<p>%s</p>", description);
	}
	g_string_append_printf(out, "<pre class=\"lql-code\">%s</pre>", highlighted);
	g_string_append_printf(out, "<div class=\"facts saved-facts\"><span>updated %s</span>"
	                       "<span>%u row%s seen</span></div>", updated_html, seen, seen == 1 ? "" : "s");
	g_string_append_printf(out,
		"<div class=\"saved-actions\">"
		"<a class=\"button\" href=\"%s\">Run</a>"
		"<a class=\"button\" href=\"%s\" title=\"RSS feed (the key in the link is its password)\">RSS feed</a>"
		"<a class=\"button\" href=\"/saved?edit=%s#new\">Edit</a>"
		"<form method=\"post\" action=\"/saved/%s/delete\">"
		"<input type=\"hidden\" name=\"csrf\" value=\"%s\">"
		"<button class=\"button\" type=\"submit\">Delete</button></form></div>"
		"<input class=\"saved-feed-url\" type=\"text\" readonly value=\"%s\" aria-label=\"Feed URL of %s\">"
		"</article>\n",
		run_html, feed_html, name, name, csrf, feed_html, name);
}

/* The form that saves (or, with replace, changes) a query. */
static void
render_form(
	GString          *out,
	const SavedForm  *form,
	const gchar      *csrf
){
	g_autofree gchar *name = web_escape(form->name != NULL ? form->name : "");
	g_autofree gchar *query = web_escape(form->query != NULL ? form->query : "");
	g_autofree gchar *description = web_escape(form->description != NULL ? form->description : "");

	g_string_append(out, "<section class=\"saved-new\" id=\"new\"><h2>Save a query</h2>");
	if (form->error != NULL) {
		g_autofree gchar *error = web_escape(form->error);

		g_string_append_printf(out, "<div class=\"notice error\"><strong>Not saved</strong>"
		                       "<pre class=\"lql-error\">%s</pre></div>", error);
	}
	g_string_append_printf(out,
		"<form class=\"saved-form\" method=\"post\" action=\"/saved\">"
		"<input type=\"hidden\" name=\"csrf\" value=\"%s\">"
		"<label for=\"saved-name\">Name</label>"
		"<input id=\"saved-name\" name=\"name\" type=\"text\" required maxlength=\"%d\" "
		"pattern=\"[a-z0-9][a-z0-9_-]*\" placeholder=\"sabaton-lyrics\" value=\"%s\">"
		"<small>a-z, 0-9, - and _; it names the feed</small>"
		"<label for=\"saved-q\">LQL query</label>"
		"<textarea id=\"saved-q\" name=\"q\" rows=\"4\" spellcheck=\"false\" required>%s</textarea>"
		"<label for=\"saved-description\">Description</label>"
		"<input id=\"saved-description\" name=\"description\" type=\"text\" maxlength=\"500\" value=\"%s\">"
		"<label><input type=\"checkbox\" name=\"replace\" value=\"1\"%s> Replace a query of the same name "
		"(it keeps its feed link)</label>"
		"<button class=\"button primary\" type=\"submit\">Save</button></form></section>\n",
		csrf, LRS_SAVED_NAME_MAX, name, query, description, form->replace ? " checked" : "");
}

/* The whole /saved page: the list, then the form. */
static HtmxResponse *
render_page(
	WebApp           *app,
	HtmxRequest      *request,
	const SavedForm  *form,
	guint             status
){
	g_autoptr(WebPrefs) prefs = web_prefs_from_request(app, request);
	g_autoptr(GString) out = g_string_new(NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) queries = NULL;
	g_autofree gchar *path = saved_path(app);
	g_autofree gchar *set_cookie = NULL;
	g_autofree gchar *csrf = web_csrf_token(app, request, &set_cookie);
	HtmxResponse *response;
	guint i;

	web_page_open(out, app, prefs, "Saved queries");
	web_page_topbar(out, prefs, NULL, prefs->category);
	g_string_append(out, "<main class=\"page saved-page\"><section class=\"results\"><h1>Saved queries</h1>"
	                     "<p class=\"meta\">Each saved query has an RSS feed: subscribe to it in a feed reader "
	                     "and every poll runs the query, so new rows show up as new items.</p>");

	/* the list */
	queries = lrs_saved_list(path, &error);
	if (queries == NULL) {
		g_autofree gchar *message = web_escape(error->message);

		g_string_append_printf(out, "<div class=\"notice error\"><strong>Cannot read the saved queries</strong>"
		                       "<pre class=\"lql-error\">%s</pre></div>", message);
	} else if (queries->len == 0) {
		g_string_append(out, "<div class=\"notice\">Nothing saved yet. Run a query on the "
		                     "<a href=\"/query\">query page</a> and choose <em>Save</em>, or use the form below.</div>");
	} else {
		for (i = 0; i < queries->len; i++)
			render_entry(out, app, request, g_ptr_array_index(queries, i), csrf);
	}
	render_form(out, form, csrf);
	g_string_append(out, "</section></main>\n");
	web_page_close(out);

	response = web_html_response(out, status);
	if (set_cookie != NULL)
		htmx_response_append_header(response, "Set-Cookie", set_cookie);
	return response;
}

static HtmxResponse *
unavailable_page(
	WebApp       *app,
	HtmxRequest  *request
){
	g_autoptr(WebPrefs) prefs = web_prefs_from_request(app, request);
	g_autofree gchar *html = web_render_error_page(app, prefs, "Saved queries are off",
		"This server does not keep saved queries (saved.enabled, lql.enabled, or a public instance "
		"without saved.allow_public).");
	g_autoptr(GString) out = g_string_new(html);

	return web_html_response(out, 404);
}

/* GET /saved */
static HtmxResponse *
handle_page(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	const gchar *edit = htmx_request_get_query_param(request, "edit");
	g_autoptr(LrsSavedQuery) editing = NULL;
	SavedForm form = { NULL, NULL, NULL, FALSE, NULL };

	(void)params;
	if (!web_saved_available(app))
		return unavailable_page(app, request);

	/* ?edit=NAME fills the form with that query; ?q= with a new one */
	if (edit != NULL && lrs_saved_name_is_valid(edit)) {
		g_autofree gchar *path = saved_path(app);

		editing = lrs_saved_lookup(path, edit, NULL);
	}
	if (editing != NULL) {
		form.name = editing->name;
		form.query = editing->query;
		form.description = editing->description;
		form.replace = TRUE;
	} else {
		form.query = htmx_request_get_query_param(request, "q");
	}
	return render_page(app, request, &form, 200);
}

/* A save waiting for its query to be planned (proof that it parses). */
typedef struct
{
	WebApp             *app;
	SoupServerMessage  *message;
	HtmxRequest        *request;
	gchar              *name;
	gchar              *text;
	gchar              *description;
	gboolean            replace;
	gboolean            api;
} SaveJob;

static void
save_job_free(
	SaveJob  *job
){
	g_object_unref(job->message);
	g_object_unref(job->request);
	g_free(job->name);
	g_free(job->text);
	g_free(job->description);
	g_free(job);
}

/* Finishes a paused message with an HtmxResponse's status, headers and body. */
static void
finish_with(
	SoupServerMessage  *message,
	HtmxResponse       *response
){
	htmx_response_apply(response, message);
	soup_server_message_unpause(message);
	g_object_unref(response);
}

static void
on_save_planned(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	SaveJob *job = user_data;
	g_autoptr(LrsLqlResult) planned = NULL;
	g_autoptr(LrsSavedQuery) saved = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = saved_path(job->app);
	g_autofree gchar *problem = NULL;
	LrsConfig *config = web_app_config(job->app);

	/* the query must plan; then it is stored */
	planned = lrs_lql_run_finish(LRS_CONTEXT(source), result, &error);
	if (planned == NULL)
		problem = error->domain == LQL_ERROR ? lql_error_format(job->text, error) : g_strdup(error->message);
	else
		saved = lrs_saved_add(path, job->name, job->text, job->description, job->replace,
		                      (guint)lrs_config_get_int(config, "saved.max_queries"), &error);
	if (problem == NULL && saved == NULL)
		problem = g_strdup(error->message);

	if (job->api) {
		if (saved == NULL) {
			g_autoptr(JsonNode) node = lrs_error_to_json(error);
			g_autofree gchar *body = lrs_json_to_string(node, FALSE);

			web_finish_message(job->message, error->domain == LQL_ERROR ? 400 : web_status_for_error(error),
			                   "application/json; charset=utf-8", body, strlen(body));
		} else {
			g_autofree gchar *url = feed_url(job->app, job->request, saved);
			g_autoptr(JsonNode) node = lrs_saved_query_to_json(saved, url);
			g_autofree gchar *body = lrs_json_to_string(node, TRUE);

			web_finish_message(job->message, 201, "application/json; charset=utf-8", body, strlen(body));
		}
	} else if (saved == NULL) {
		SavedForm form = { job->name, job->text, job->description, job->replace, problem };
		guint status = error->domain == LRS_ERROR ? web_status_for_error(error) : 400;

		finish_with(job->message, render_page(job->app, job->request, &form, status));
	} else {
		g_autofree gchar *location = g_strdup_printf("/saved#saved-%s", saved->name);

		finish_with(job->message, see_other(location));
	}
	save_job_free(job);
}

/* Starts a save (the page's POST and the API's): plans the query, then
 * stores it in on_save_planned(). */
static HtmxResponse *
start_save(
	WebApp       *app,
	HtmxRequest  *request,
	const gchar  *name,
	const gchar  *q,
	const gchar  *description,
	gboolean      replace,
	gboolean      api
){
	g_autoptr(WebPrefs) prefs = web_prefs_from_request(app, request);
	g_autoptr(LrsQuery) base = NULL;
	g_autoptr(GError) error = NULL;
	SaveJob *job;

	if (q == NULL || q[strspn(q, " \t\r\n")] == '\0') {
		if (api)
			return web_json_error(400, "invalid_argument", "missing parameter 'q'");
		{
			SavedForm form = { name, q, description, replace, "The query is empty." };

			return render_page(app, request, &form, 400);
		}
	}
	if ((gint64)strlen(q) > lrs_config_get_int(web_app_config(app), "lql.max_query_chars")) {
		if (api)
			return web_json_error(413, "too_large", "the query is longer than lql.max_query_chars");
		{
			SavedForm form = { name, q, description, replace, "The query is longer than lql.max_query_chars." };

			return render_page(app, request, &form, 413);
		}
	}
	base = web_query_defaults_from_request(app, request, prefs, &error);
	if (base == NULL) {
		if (api)
			return web_json_error(400, "invalid_argument", error->message);
		{
			SavedForm form = { name, q, description, replace, error->message };

			return render_page(app, request, &form, 400);
		}
	}

	job = g_new0(SaveJob, 1);
	job->app = app;
	job->message = g_object_ref(htmx_request_get_message(request));
	job->request = g_object_ref(request);
	job->name = g_strdup(name != NULL ? name : "");
	job->text = lrs_lql_normalize(lrs_context_get_lql_environment(app->context), q);
	job->description = description != NULL && description[0] != '\0' ? g_strdup(description) : NULL;
	job->replace = replace;
	job->api = api;
	soup_server_message_pause(job->message);
	lrs_lql_run_async(app->context, job->text, base, NULL, TRUE, NULL, on_save_planned, job);
	return htmx_response_new_streaming();
}

static gboolean
form_true(
	const gchar  *value
){
	return g_strcmp0(value, "1") == 0 || g_strcmp0(value, "true") == 0 || g_strcmp0(value, "on") == 0;
}

/* POST /saved */
static HtmxResponse *
handle_save(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;

	(void)params;
	if (!web_saved_available(app))
		return unavailable_page(app, request);
	if (!web_form_trusted(app, request)) {
		g_autoptr(WebPrefs) prefs = web_prefs_from_request(app, request);
		g_autofree gchar *html = web_render_error_page(app, prefs, "Not saved",
			"The form expired or came from another site. Reload the saved queries page and try again.");
		g_autoptr(GString) out = g_string_new(html);

		return web_html_response(out, 403);
	}
	return start_save(app, request,
	                  htmx_request_get_form_value(request, "name"),
	                  htmx_request_get_form_value(request, "q"),
	                  htmx_request_get_form_value(request, "description"),
	                  form_true(htmx_request_get_form_value(request, "replace")), FALSE);
}

/* POST /saved/:name/delete */
static HtmxResponse *
handle_delete(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	const gchar *name = params != NULL ? g_hash_table_lookup(params, "name") : NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(GError) error = NULL;

	if (!web_saved_available(app))
		return unavailable_page(app, request);
	if (!web_form_trusted(app, request)) {
		g_autoptr(WebPrefs) prefs = web_prefs_from_request(app, request);
		g_autofree gchar *html = web_render_error_page(app, prefs, "Not deleted",
			"The form expired or came from another site. Reload the saved queries page and try again.");
		g_autoptr(GString) out = g_string_new(html);

		return web_html_response(out, 403);
	}
	path = saved_path(app);
	if (name == NULL || !lrs_saved_remove(path, name, &error)) {
		SavedForm form = { NULL, NULL, NULL, FALSE, error != NULL ? error->message : "no such saved query" };

		return render_page(app, request, &form, error != NULL ? web_status_for_error(error) : 404);
	}
	return see_other("/saved");
}

/* ------------------------------------------------------------------------ */
/* /feeds/:name                                                             */
/* ------------------------------------------------------------------------ */

typedef struct
{
	WebApp             *app;
	SoupServerMessage  *message;
	gchar              *name;
	gchar              *link;     /* the channel's link: /saved#saved-NAME */
	gchar              *query;    /* the saved query's text */
} FeedJob;

static void
feed_job_free(
	FeedJob  *job
){
	g_object_unref(job->message);
	g_free(job->name);
	g_free(job->link);
	g_free(job->query);
	g_free(job);
}

static void
finish_text(
	SoupServerMessage  *message,
	guint               status,
	const gchar        *text
){
	web_finish_message(message, status, "text/plain; charset=utf-8", text, strlen(text));
}

static void
on_feed_done(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	FeedJob *job = user_data;
	g_autoptr(LrsLqlResult) out = NULL;
	g_autoptr(LrsSavedQuery) saved = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = saved_path(job->app);
	g_autofree gchar *rss = NULL;

	/* the run; a failed one is not recorded */
	out = lrs_lql_run_finish(LRS_CONTEXT(source), result, &error);
	if (out == NULL) {
		g_autofree gchar *text = g_strdup_printf("the saved query '%s' failed: %s\n", job->name, error->message);

		g_warning("feed %s: %s", job->name, error->message);
		finish_text(job->message, error->domain == LQL_ERROR && error->code != LQL_ERROR_SOURCE ? 500 : 502, text);
		feed_job_free(job);
		return;
	}

	/* new rows get the current time, then the feed */
	saved = lrs_saved_record(path, job->name, out,
	                         (guint)lrs_config_get_int(web_app_config(job->app), "saved.max_seen"), &error);
	if (saved == NULL) {
		g_autofree gchar *text = g_strdup_printf("cannot record the feed '%s': %s\n", job->name, error->message);

		g_warning("feed %s: %s", job->name, error->message);
		finish_text(job->message, web_status_for_error(error), text);
		feed_job_free(job);
		return;
	}
	rss = lrs_saved_feed(saved, out, job->link);
	/* a research answer is served again for a while (see handle_feed) */
	if (out->table != NULL && lrs_lql_table_is_research(out->table) &&
	    lrs_config_get_int(web_app_config(job->app), "saved.research_min_interval") > 0) {
		WebFeedCache *cache = g_new0(WebFeedCache, 1);

		cache->query = g_strdup(job->query);
		cache->rss = g_strdup(rss);
		cache->at = g_get_monotonic_time();
		g_hash_table_replace(job->app->feed_cache, g_strdup(job->name), cache);
	}
	web_finish_message(job->message, 200, "application/rss+xml; charset=utf-8", rss, strlen(rss));
	feed_job_free(job);
}

/**
 * web_feed_cache_free:
 * @data: (type WebFeedCache): a cache entry
 *
 * Frees a research feed's cached run.
 */
void
web_feed_cache_free(
	gpointer  data
){
	WebFeedCache *cache = data;

	g_free(cache->query);
	g_free(cache->rss);
	g_free(cache);
}

/* GET /feeds/:name?key=KEY */
static HtmxResponse *
handle_feed(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	const gchar *name = params != NULL ? g_hash_table_lookup(params, "name") : NULL;
	const gchar *key = htmx_request_get_query_param(request, "key");
	g_autoptr(WebPrefs) prefs = NULL;
	g_autoptr(LrsSavedQuery) saved = NULL;
	g_autoptr(LrsQuery) base = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *site = NULL;
	HtmxResponse *response;
	FeedJob *job;

	if (!web_saved_available(app)) {
		response = htmx_response_new_with_content("saved queries are off on this server\n");
		htmx_response_set_status(response, 404);
		return response;
	}

	/* an unknown name and a wrong key look the same */
	path = saved_path(app);
	if (name != NULL && lrs_saved_name_is_valid(name))
		saved = lrs_saved_lookup(path, name, &error);
	if (saved == NULL || !lrs_saved_query_key_matches(saved, key)) {
		if (error != NULL && !g_error_matches(error, LRS_ERROR, LRS_ERROR_NOT_FOUND))
			g_warning("feed %s: %s", name, error->message);
		response = htmx_response_new_with_content("no such feed\n");
		htmx_response_set_status(response, 404);
		htmx_response_set_content_type(response, "text/plain; charset=utf-8");
		return response;
	}

	/* a research query's feed is its last answer until
	 * saved.research_min_interval has passed: each run reads pages and
	 * asks a model, and feed readers poll every few minutes */
	{
		WebFeedCache *cache = g_hash_table_lookup(app->feed_cache, saved->name);
		gint64 interval = lrs_config_get_int(web_app_config(app), "saved.research_min_interval");

		if (cache != NULL && g_strcmp0(cache->query, saved->query) == 0 &&
		    g_get_monotonic_time() - cache->at < interval * G_USEC_PER_SEC) {
			response = htmx_response_new_with_content(cache->rss);
			htmx_response_set_content_type(response, "application/rss+xml; charset=utf-8");
			return response;
		}
	}

	/* a feed reader has no cookies: the instance's defaults, plus any
	 * search parameters in the feed URL */
	prefs = web_prefs_from_request(app, request);
	base = web_query_defaults_from_request(app, request, prefs, &error);
	if (base == NULL) {
		response = htmx_response_new_with_content(error->message);
		htmx_response_set_status(response, 400);
		return response;
	}

	site = web_base_url(app, request);
	job = g_new0(FeedJob, 1);
	job->app = app;
	job->message = g_object_ref(htmx_request_get_message(request));
	job->name = g_strdup(saved->name);
	job->query = g_strdup(saved->query);
	job->link = g_strdup_printf("%s/saved#saved-%s", site, saved->name);
	soup_server_message_pause(job->message);
	lrs_lql_run_async(app->context, saved->query, base, NULL, FALSE, NULL, on_feed_done, job);
	return htmx_response_new_streaming();
}

/* ------------------------------------------------------------------------ */
/* /api/v1/saved                                                            */
/* ------------------------------------------------------------------------ */

static HtmxResponse *
api_unavailable(void)
{
	return web_json_error(404, "not_found",
	                      "saved queries are off on this server (saved.enabled, lql.enabled, saved.allow_public)");
}

/* A request parameter from the query string or, for POST, the form. */
static const gchar *
api_param(
	HtmxRequest  *request,
	const gchar  *name
){
	const gchar *v = htmx_request_get_query_param(request, name);

	if (v == NULL && htmx_request_get_method(request) == HTMX_METHOD_POST)
		v = htmx_request_get_form_value(request, name);
	return v;
}

/* GET /api/v1/saved */
static HtmxResponse *
handle_api_list(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	g_autoptr(GPtrArray) queries = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonBuilder) b = json_builder_new();
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar *path = NULL;
	guint i;

	(void)params;
	if (!web_saved_available(app))
		return api_unavailable();
	path = saved_path(app);
	queries = lrs_saved_list(path, &error);
	if (queries == NULL)
		return web_json_error(web_status_for_error(error), "internal", error->message);

	json_builder_begin_object(b);
	json_builder_set_member_name(b, "schema");
	json_builder_add_string_value(b, "libresearch.saved-list/1");
	json_builder_set_member_name(b, "queries");
	json_builder_begin_array(b);
	for (i = 0; i < queries->len; i++) {
		LrsSavedQuery *query = g_ptr_array_index(queries, i);
		g_autofree gchar *url = feed_url(app, request, query);

		json_builder_add_value(b, lrs_saved_query_to_json(query, url));
	}
	json_builder_end_array(b);
	json_builder_end_object(b);
	root = json_builder_get_root(b);
	return web_json_response(root, 200);
}

/* POST /api/v1/saved */
static HtmxResponse *
handle_api_create(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	const gchar *name = api_param(request, "name");

	(void)params;
	if (!web_saved_available(app))
		return api_unavailable();
	if (cross_site(app, request))
		return web_json_error(403, "forbidden", "cross-site request refused");
	if (!lrs_saved_name_is_valid(name))
		return web_json_error(400, "invalid_argument",
		                      "'name' must be 1 to 64 of a-z, 0-9, '-' and '_', starting with a letter or digit");
	return start_save(app, request, name, api_param(request, "q"), api_param(request, "description"),
	                  form_true(api_param(request, "replace")), TRUE);
}

/* GET /api/v1/saved/:name */
static HtmxResponse *
handle_api_get(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	const gchar *name = params != NULL ? g_hash_table_lookup(params, "name") : NULL;
	g_autoptr(LrsSavedQuery) saved = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *url = NULL;

	if (!web_saved_available(app))
		return api_unavailable();
	path = saved_path(app);
	saved = name != NULL ? lrs_saved_lookup(path, name, &error) : NULL;
	if (saved == NULL)
		return web_json_error(error != NULL ? web_status_for_error(error) : 404, "not_found",
		                      error != NULL ? error->message : "no such saved query");
	url = feed_url(app, request, saved);
	node = lrs_saved_query_to_json(saved, url);
	return web_json_response(node, 200);
}

/* DELETE /api/v1/saved/:name */
static HtmxResponse *
handle_api_delete(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	const gchar *name = params != NULL ? g_hash_table_lookup(params, "name") : NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonBuilder) b = NULL;
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar *path = NULL;

	if (!web_saved_available(app))
		return api_unavailable();
	if (cross_site(app, request))
		return web_json_error(403, "forbidden", "cross-site request refused");
	path = saved_path(app);
	if (name == NULL || !lrs_saved_remove(path, name, &error))
		return web_json_error(error != NULL ? web_status_for_error(error) : 404, "not_found",
		                      error != NULL ? error->message : "no such saved query");
	b = json_builder_new();
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "deleted");
	json_builder_add_string_value(b, name);
	json_builder_end_object(b);
	root = json_builder_get_root(b);
	return web_json_response(root, 200);
}

/**
 * web_saved_register:
 * @app: the application
 * @router: the router
 *
 * Adds /saved, /feeds/:name and /api/v1/saved (before the API's
 * catch-all).
 */
void
web_saved_register(
	WebApp      *app,
	HtmxRouter  *router
){
	htmx_router_get(router, "/api/v1/saved", handle_api_list, app);
	htmx_router_post(router, "/api/v1/saved", handle_api_create, app);
	htmx_router_get(router, "/api/v1/saved/:name", handle_api_get, app);
	htmx_router_delete(router, "/api/v1/saved/:name", handle_api_delete, app);
	htmx_router_get(router, "/saved", handle_page, app);
	htmx_router_post(router, "/saved", handle_save, app);
	htmx_router_post(router, "/saved/:name/delete", handle_delete, app);
	htmx_router_get(router, "/feeds/:name", handle_feed, app);
}
