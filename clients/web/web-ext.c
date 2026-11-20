/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* web-ext.c - routes, panels and CSS contributed by LrsWebExtension modules */

#include "web-app.h"

#include <string.h>

/*
 * A module implementing LrsWebExtension (the AI assistant, for one) gets:
 *   - GET and POST /x/<mount>/<action>, answered by the module
 *   - a panel at the top of the results page sidebar
 *   - CSS appended to /static/themes.css
 * The daemon owns HTTP: it refuses cross-site POSTs, rate-limits POSTs
 * (see web-app.c), and sends replies with no-store and its security
 * headers. Extensions are looked up per request, so a reload that swaps
 * the context swaps them too.
 */

/**
 * web_ext_find:
 * @app: the application
 * @mount: a mount name ("research")
 *
 * Returns: (transfer none) (nullable): the active extension mounted at
 *   @mount, or %NULL
 */
LrsWebExtension *
web_ext_find(
	WebApp       *app,
	const gchar  *mount
){
	g_autoptr(GPtrArray) extensions = NULL;
	guint i;

	extensions = lrs_module_manager_get_implementors(lrs_context_get_modules(app->context),
	                                                 LRS_TYPE_WEB_EXTENSION);
	for (i = 0; i < extensions->len; i++) {
		LrsWebExtension *ext = g_ptr_array_index(extensions, i);

		if (g_strcmp0(lrs_web_extension_get_mount(ext), mount) == 0)
			return ext;
	}
	return NULL;
}

/* Copies every pair of @from (may be NULL) into @to. */
static void
copy_params(
	GHashTable  *to,
	GHashTable  *from
){
	GHashTableIter iter;
	gpointer key;
	gpointer value;

	if (from == NULL)
		return;
	g_hash_table_iter_init(&iter, from);
	while (g_hash_table_iter_next(&iter, &key, &value))
		g_hash_table_replace(to, g_strdup(key), g_strdup(value));
}

typedef struct
{
	SoupServerMessage  *message;
	LrsWebExtension    *extension;
} ExtJob;

static void
on_extension_reply(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	ExtJob *job = user_data;
	g_autoptr(LrsWebReply) reply = NULL;
	g_autoptr(GError) error = NULL;

	reply = lrs_web_extension_handle_finish(LRS_WEB_EXTENSION(source), result, &error);
	if (reply == NULL) {
		g_autofree gchar *escaped = web_escape(error != NULL ? error->message : "failed");
		g_autofree gchar *body = g_strdup_printf("<div class=\"notice error\">%s</div>", escaped);

		g_message("web extension %s: %s", lrs_web_extension_get_mount(job->extension),
		          error != NULL ? error->message : "failed");
		web_finish_message(job->message, web_status_for_error(error), "text/html; charset=utf-8",
		                   body, strlen(body));
	} else {
		web_finish_message(job->message, reply->status, reply->content_type,
		                   reply->body, strlen(reply->body));
	}
	g_object_unref(job->extension);
	g_object_unref(job->message);
	g_free(job);
}

/* GET or POST /x/:mount/:action */
static HtmxResponse *
handle_extension(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	const gchar *mount = params != NULL ? g_hash_table_lookup(params, "mount") : NULL;
	const gchar *action = params != NULL ? g_hash_table_lookup(params, "action") : NULL;
	gboolean post = htmx_request_get_method(request) == HTMX_METHOD_POST;
	SoupMessageHeaders *headers = soup_server_message_get_request_headers(htmx_request_get_message(request));
	LrsWebExtension *ext;
	g_autoptr(LrsWebRequest) web_request = NULL;
	g_autofree gchar *mount_url = NULL;
	g_autofree gchar *client = NULL;
	ExtJob *job;

	ext = mount != NULL ? web_ext_find(app, mount) : NULL;
	if (ext == NULL)
		return htmx_response_not_found();

	/* a page on another site may not make the visitor's browser post here */
	if (post && headers != NULL &&
	    (g_strcmp0(soup_message_headers_get_one(headers, "Sec-Fetch-Site"), "cross-site") == 0 ||
	     !web_origin_allowed(app, request))) {
		HtmxResponse *response = htmx_response_new_with_content("cross-site request refused");

		htmx_response_set_status(response, 403);
		return response;
	}

	mount_url = g_strconcat("/x/", mount, NULL);
	client = web_client_address(app, request);
	web_request = lrs_web_request_new(post ? "POST" : "GET", action, mount_url, client);
	copy_params(web_request->query, htmx_request_get_query_params(request));
	if (post)
		copy_params(web_request->form, htmx_request_get_form_data(request));

	job = g_new0(ExtJob, 1);
	job->message = g_object_ref(htmx_request_get_message(request));
	job->extension = g_object_ref(ext);
	soup_server_message_pause(job->message);
	lrs_web_extension_handle_async(ext, web_request, NULL, on_extension_reply, job);
	return htmx_response_new_streaming();
}

/**
 * web_ext_render_panels:
 * @out: the page being built
 * @app: the application
 * @response: the search being shown
 *
 * Appends every active extension's results panel, in module priority
 * order. Panels are trusted HTML from loaded modules.
 */
void
web_ext_render_panels(
	GString            *out,
	WebApp             *app,
	LrsSearchResponse  *response
){
	g_autoptr(GPtrArray) extensions = NULL;
	guint i;

	extensions = lrs_module_manager_get_implementors(lrs_context_get_modules(app->context),
	                                                 LRS_TYPE_WEB_EXTENSION);
	for (i = 0; i < extensions->len; i++) {
		LrsWebExtension *ext = g_ptr_array_index(extensions, i);
		g_autofree gchar *mount_url = g_strconcat("/x/", lrs_web_extension_get_mount(ext), NULL);
		g_autoptr(LrsWebRequest) page = lrs_web_request_new("GET", "", mount_url, NULL);
		g_autofree gchar *panel = lrs_web_extension_render_panel(ext, response, page);

		if (panel != NULL)
			g_string_append(out, panel);
	}
}

/**
 * web_ext_render_result_actions:
 * @out: the page being built
 * @app: the application
 * @result: the result whose facts row is being built
 *
 * Appends every active extension's actions for @result (trusted HTML
 * from loaded modules).
 */
void
web_ext_render_result_actions(
	GString    *out,
	WebApp     *app,
	LrsResult  *result
){
	g_autoptr(GPtrArray) extensions = NULL;
	guint i;

	extensions = lrs_module_manager_get_implementors(lrs_context_get_modules(app->context),
	                                                 LRS_TYPE_WEB_EXTENSION);
	for (i = 0; i < extensions->len; i++) {
		LrsWebExtension *ext = g_ptr_array_index(extensions, i);
		g_autofree gchar *mount_url = g_strconcat("/x/", lrs_web_extension_get_mount(ext), NULL);
		g_autoptr(LrsWebRequest) page = lrs_web_request_new("GET", "", mount_url, NULL);
		g_autofree gchar *html = lrs_web_extension_render_result_actions(ext, result, page);

		if (html != NULL)
			g_string_append(out, html);
	}
}

/**
 * web_ext_append_css:
 * @css: the generated themes.css being built
 * @app: the application
 *
 * Appends the CSS of every active extension.
 */
void
web_ext_append_css(
	GString  *css,
	WebApp   *app
){
	g_autoptr(GPtrArray) extensions = NULL;
	guint i;

	extensions = lrs_module_manager_get_implementors(lrs_context_get_modules(app->context),
	                                                 LRS_TYPE_WEB_EXTENSION);
	for (i = 0; i < extensions->len; i++) {
		LrsWebExtension *ext = g_ptr_array_index(extensions, i);
		g_autofree gchar *extra = lrs_web_extension_get_css(ext);

		if (extra == NULL)
			continue;
		g_string_append_printf(css, "/* from module %s */\n%s\n",
		                       lrs_web_extension_get_mount(ext), extra);
	}
}

/**
 * web_ext_register:
 * @app: the application
 * @router: the router
 *
 * Registers GET and POST /x/:mount/:action.
 */
void
web_ext_register(
	WebApp      *app,
	HtmxRouter  *router
){
	htmx_router_get(router, "/x/:mount/:action", handle_extension, app);
	htmx_router_post(router, "/x/:mount/:action", handle_extension, app);
}
