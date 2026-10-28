/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* web-proxy.c - /proxy: the image proxy behind the SSRF guard */

#include "web-app.h"

#include <string.h>

/*
 * Thumbnails are loaded through /proxy?url=... so third-party image hosts
 * never see a visitor's address or Referer. Every fetch goes through
 * lrs_safe_fetch (public addresses only, redirects re-validated, size and
 * time limits, image/... only), and responses are cached under the "media"
 * namespace for cache.ttl_media seconds.
 */

typedef struct
{
	WebApp             *app;
	SoupServerMessage  *message;
	gchar              *url;
} ProxyJob;

static void
proxy_job_free(
	ProxyJob  *job
){
	g_object_unref(job->message);
	g_free(job->url);
	g_free(job);
}

static void
send_image(
	SoupServerMessage  *message,
	GBytes             *body,
	const gchar        *content_type
){
	SoupMessageHeaders *headers = soup_server_message_get_response_headers(message);
	gsize length;
	const gchar *data = g_bytes_get_data(body, &length);

	soup_server_message_set_status(message, 200, NULL);
	soup_server_message_set_response(message, content_type, SOUP_MEMORY_COPY, data, length);
	soup_message_headers_replace(headers, "Cache-Control", "public, max-age=86400");
	/* an SVG served from our origin must not be able to run script */
	soup_message_headers_replace(headers, "Content-Security-Policy",
	                             "default-src 'none'; style-src 'unsafe-inline'; sandbox");
	soup_message_headers_replace(headers, "Content-Disposition", "inline");
	soup_server_message_unpause(message);
}

static void
on_fetched(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	ProxyJob *job = user_data;
	g_autoptr(GBytes) body = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *content_type = NULL;
	LrsCache *cache;

	(void)source;
	body = lrs_safe_fetch_finish(result, &content_type, NULL, &error);
	if (body == NULL) {
		guint status = web_status_for_error(error);

		g_debug("proxy: %s", error->message);
		web_finish_message(job->message, status, "text/plain; charset=utf-8",
		                   error->message, strlen(error->message));
		proxy_job_free(job);
		return;
	}
	cache = lrs_context_get_cache(job->app->context);
	if (cache != NULL)
		lrs_cache_store(cache, "media", job->url, body, content_type, NULL);
	send_image(job->message, body, content_type);
	proxy_job_free(job);
}

static HtmxResponse *
handle_proxy(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	LrsConfig *config = web_app_config(app);
	const gchar *url = htmx_request_get_query_param(request, "url");
	SoupServerMessage *message = htmx_request_get_message(request);
	g_autoptr(GError) error = NULL;
	LrsSafeFetchOptions options;
	LrsCache *cache;
	ProxyJob *job;

	(void)params;
	if (!lrs_safe_fetch_check_url(url, &error)) {
		HtmxResponse *response = htmx_response_new_with_content(error->message);

		htmx_response_set_status(response, web_status_for_error(error));
		htmx_response_set_content_type(response, "text/plain; charset=utf-8");
		return response;
	}

	cache = lrs_context_get_cache(app->context);
	if (cache != NULL) {
		g_autofree gchar *type = NULL;
		g_autoptr(GBytes) cached = lrs_cache_lookup(cache, "media", url,
		                                            lrs_config_get_int(config, "cache.ttl_media"), &type);

		if (cached != NULL && type != NULL && g_str_has_prefix(type, "image/")) {
			HtmxResponse *response = htmx_response_new();

			htmx_response_set_bytes(response, cached);
			htmx_response_set_content_type(response, type);
			htmx_response_add_header(response, "Cache-Control", "public, max-age=86400");
			htmx_response_add_header(response, "Content-Security-Policy",
			                         "default-src 'none'; style-src 'unsafe-inline'; sandbox");
			return response;
		}
	}

	memset(&options, 0, sizeof options);
	options.max_bytes = (gsize)lrs_config_get_int(config, "safe_fetch.max_bytes");
	options.timeout_ms = (guint)lrs_config_get_int(config, "safe_fetch.timeout_ms");
	options.max_redirects = (guint)lrs_config_get_int(config, "safe_fetch.max_redirects");
	options.allow_private = lrs_config_get_bool(config, "safe_fetch.allow_private") &&
	                        !lrs_config_get_bool(config, "server.public");
	options.require_type_prefix = "image/";

	job = g_new0(ProxyJob, 1);
	job->app = app;
	job->message = g_object_ref(message);
	job->url = g_strdup(url);
	soup_server_message_pause(message);
	lrs_safe_fetch_async(lrs_context_get_http_client(app->context), url, &options, NULL,
	                     on_fetched, job);
	return htmx_response_new_streaming();
}

/**
 * web_proxy_register:
 * @app: the application
 * @router: the router
 *
 * Registers /proxy.
 */
void
web_proxy_register(
	WebApp      *app,
	HtmxRouter  *router
){
	htmx_router_get(router, "/proxy", handle_proxy, app);
}
