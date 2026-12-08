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
 *
 * Speed, since a results page asks for dozens of these at once and a
 * browser opens only a few connections to us:
 *   - images time out after safe_fetch.media_timeout_ms (5 s), not the
 *     page-fetch timeout, so a slow host cannot hold a connection long;
 *   - a failure or refusal (a favicon that is really an HTML page, a dead
 *     host) is remembered for cache.ttl_media_miss seconds under
 *     "media-miss" and answered at once, with a Cache-Control the browser
 *     keeps too, instead of being fetched again on every page;
 *   - simultaneous requests for one URL (the same favicon on several
 *     results) share a single fetch.
 */

/* Sends a fetched or cached image. */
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

/* Sends a failure; remembered by the browser for @max_age seconds. */
static void
send_failure(
	SoupServerMessage  *message,
	guint               status,
	const gchar        *text,
	gint64              max_age
){
	SoupMessageHeaders *headers = soup_server_message_get_response_headers(message);

	soup_server_message_set_status(message, status, NULL);
	soup_server_message_set_response(message, "text/plain; charset=utf-8", SOUP_MEMORY_COPY, text, strlen(text));
	if (max_age > 0) {
		g_autofree gchar *value = g_strdup_printf("public, max-age=%" G_GINT64_FORMAT, max_age);

		soup_message_headers_replace(headers, "Cache-Control", value);
	} else {
		soup_message_headers_replace(headers, "Cache-Control", "no-store");
	}
	soup_server_message_unpause(message);
}

typedef struct
{
	WebApp  *app;
	gchar   *url;
} ProxyJob;

static void
on_fetched(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	ProxyJob *job = user_data;
	LrsConfig *config = web_app_config(job->app);
	gint64 miss_ttl = lrs_config_get_int(config, "cache.ttl_media_miss");
	LrsCache *cache = lrs_context_get_cache(job->app->context);
	g_autoptr(GBytes) body = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *content_type = NULL;
	g_autoptr(GPtrArray) waiting = NULL;
	gpointer stolen_key = NULL;
	gpointer stolen = NULL;
	guint status = 200;
	guint i;

	(void)source;
	body = lrs_safe_fetch_finish(result, &content_type, NULL, &error);
	if (g_hash_table_steal_extended(job->app->proxy_inflight, job->url, &stolen_key, &stolen)) {
		g_free(stolen_key);
		waiting = stolen;
	}

	if (body == NULL) {
		status = web_status_for_error(error);
		g_debug("proxy: %s: %s", job->url, error->message);
		/* remembered: the next page asking for it is answered at once */
		if (cache != NULL && miss_ttl > 0) {
			g_autofree gchar *code = g_strdup_printf("%u", status);
			g_autoptr(GBytes) why = g_bytes_new(error->message, strlen(error->message));

			lrs_cache_store(cache, "media-miss", job->url, why, code, NULL);
		}
	} else if (cache != NULL) {
		lrs_cache_store(cache, "media", job->url, body, content_type, NULL);
	}

	for (i = 0; waiting != NULL && i < waiting->len; i++) {
		SoupServerMessage *message = g_ptr_array_index(waiting, i);

		if (body != NULL)
			send_image(message, body, content_type);
		else
			send_failure(message, status, error->message, miss_ttl);
	}
	g_free(job->url);
	g_free(job);
}

/* An immediate response with the security headers of an image. */
static HtmxResponse *
cached_image_response(
	GBytes       *bytes,
	const gchar  *type
){
	HtmxResponse *response = htmx_response_new();

	htmx_response_set_bytes(response, bytes);
	htmx_response_set_content_type(response, type);
	htmx_response_add_header(response, "Cache-Control", "public, max-age=86400");
	htmx_response_add_header(response, "Content-Security-Policy",
	                         "default-src 'none'; style-src 'unsafe-inline'; sandbox");
	return response;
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
	LrsSafeFetchOptions options = { 0 };
	LrsCache *cache;
	GPtrArray *waiting;
	ProxyJob *job;

	(void)params;
	if (!lrs_safe_fetch_check_url(url, &error)) {
		HtmxResponse *response = htmx_response_new_with_content(error->message);

		htmx_response_set_status(response, web_status_for_error(error));
		htmx_response_set_content_type(response, "text/plain; charset=utf-8");
		return response;
	}

	/* the image, or a recent failure, from the cache */
	cache = lrs_context_get_cache(app->context);
	if (cache != NULL) {
		g_autofree gchar *type = NULL;
		g_autoptr(GBytes) cached = lrs_cache_lookup(cache, "media", url,
		                                            lrs_config_get_int(config, "cache.ttl_media"), &type);
		gint64 miss_ttl = lrs_config_get_int(config, "cache.ttl_media_miss");
		g_autofree gchar *code = NULL;
		g_autoptr(GBytes) missed = NULL;

		if (cached != NULL && type != NULL && g_str_has_prefix(type, "image/"))
			return cached_image_response(cached, type);
		if (miss_ttl > 0)
			missed = lrs_cache_lookup(cache, "media-miss", url, miss_ttl, &code);
		if (missed != NULL) {
			g_autofree gchar *text = g_strndup(g_bytes_get_data(missed, NULL), g_bytes_get_size(missed));
			g_autofree gchar *max_age = g_strdup_printf("public, max-age=%" G_GINT64_FORMAT, miss_ttl);
			guint status = code != NULL ? (guint)g_ascii_strtoull(code, NULL, 10) : 502;
			HtmxResponse *response = htmx_response_new_with_content(text);

			htmx_response_set_status(response, status >= 400 && status < 600 ? status : 502);
			htmx_response_set_content_type(response, "text/plain; charset=utf-8");
			htmx_response_add_header(response, "Cache-Control", max_age);
			return response;
		}
	}

	/* a fetch of this URL is already running: wait for it */
	soup_server_message_pause(message);
	waiting = g_hash_table_lookup(app->proxy_inflight, url);
	if (waiting != NULL) {
		g_ptr_array_add(waiting, g_object_ref(message));
		return htmx_response_new_streaming();
	}
	waiting = g_ptr_array_new_with_free_func(g_object_unref);
	g_ptr_array_add(waiting, g_object_ref(message));
	g_hash_table_insert(app->proxy_inflight, g_strdup(url), waiting);

	memset(&options, 0, sizeof options);
	options.max_bytes = (gsize)lrs_config_get_int(config, "safe_fetch.max_bytes");
	options.timeout_ms = (guint)lrs_config_get_int(config, "safe_fetch.media_timeout_ms");
	options.max_redirects = (guint)lrs_config_get_int(config, "safe_fetch.max_redirects");
	options.allow_private = lrs_config_get_bool(config, "safe_fetch.allow_private") &&
	                        !lrs_config_get_bool(config, "server.public");
	options.require_type_prefix = "image/";

	job = g_new0(ProxyJob, 1);
	job->app = app;
	job->url = g_strdup(url);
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
