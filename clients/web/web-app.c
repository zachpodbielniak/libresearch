/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* web-app.c - libresearchd composition, middleware and reload */

#include "web-app.h"

#include <string.h>

/*
 * Middleware, in order, around every route:
 *
 *   1. security headers   CSP (no inline script/style), no-referrer,
 *                         nosniff, frame-ancestors none
 *   1b. Host check        unless server.public, only names we answer to
 *                         (defeats DNS rebinding)
 *   2. CORS               /api only, origins from api.cors_origins;
 *                         answers OPTIONS preflights
 *   3. API gate           api.enabled, bearer tokens (api.require_token;
 *                         /api/v1/config always needs one)
 *   4. rate limiting      token buckets per client address and scope
 *                         (search pages, API, image proxy) when
 *                         rate_limit.enabled or server.public
 *   5. the router
 *
 * Machine endpoints are /api/... plus /search with a non-HTML format (the
 * SearXNG-compatible API); they get JSON errors, pages get HTML.
 */

#define CSP_HEAD "default-src 'none'; script-src 'self'; style-src 'self'; img-src 'self' "
#define CSP_TAIL "; connect-src 'self'; form-action 'self'; base-uri 'none'; frame-ancestors 'none'"

/**
 * web_app_config:
 * @app: the application
 *
 * Returns: (transfer none): the live configuration
 */
LrsConfig *
web_app_config(
	WebApp  *app
){
	return lrs_context_get_config(app->context);
}

static gboolean
is_api_request(
	HtmxRequest  *request
){
	const gchar *path = htmx_request_get_path(request);
	const gchar *format;

	if (g_str_has_prefix(path, "/api/"))
		return TRUE;
	if (g_strcmp0(path, "/search") != 0)
		return FALSE;
	format = htmx_request_get_query_param(request, "format");
	return format != NULL && format[0] != '\0' && g_strcmp0(format, "html") != 0;
}

static void
set_error(
	HtmxContext  *context,
	HtmxRequest  *request,
	WebApp       *app,
	guint         status,
	const gchar  *code,
	const gchar  *message
){
	HtmxResponse *response;

	if (is_api_request(request) || web_wants_json(request)) {
		response = web_json_error(status, code, message);
	} else {
		g_autoptr(WebPrefs) prefs = web_prefs_from_request(app, request);
		g_autofree gchar *html = web_render_error_page(app, prefs, code, message);

		response = htmx_response_new_with_content(html);
		htmx_response_set_status(response, status);
		htmx_response_set_content_type(response, "text/html; charset=utf-8");
	}
	htmx_context_set_response(context, response);
}

/* 1. security headers, set on the message so streamed replies get them */
static void
security_middleware(
	HtmxContext         *context,
	HtmxMiddlewareNext   next,
	gpointer             next_data,
	gpointer             user_data
){
	WebApp *app = user_data;
	HtmxRequest *request = htmx_context_get_request(context);
	SoupMessageHeaders *headers = soup_server_message_get_response_headers(
		htmx_request_get_message(request));
	g_autofree gchar *csp = NULL;

	/* without the image proxy, thumbnails load straight from the engines */
	csp = g_strconcat(CSP_HEAD, lrs_config_get_bool(web_app_config(app), "server.public") ?
	                  "data:" : "data: https:", CSP_TAIL, NULL);
	soup_message_headers_replace(headers, "Content-Security-Policy", csp);
	soup_message_headers_replace(headers, "Referrer-Policy", "no-referrer");
	soup_message_headers_replace(headers, "X-Content-Type-Options", "nosniff");
	soup_message_headers_replace(headers, "X-Frame-Options", "DENY");
	soup_message_headers_replace(headers, "Permissions-Policy",
	                             "interest-cohort=(), geolocation=(), camera=(), microphone=()");
	if (lrs_config_get_bool(web_app_config(app), "server.public"))
		soup_message_headers_replace(headers, "Strict-Transport-Security", "max-age=31536000");
	next(context, next_data);
}

/*
 * Whether @name (a Host header's host part, lower case, no port, no
 * brackets) is one this instance answers to:
 *
 *   - any IP address: a page cannot rebind a literal address
 *   - localhost and *.localhost, which browsers resolve to loopback
 *     themselves
 *   - this machine's host name, and that name under .local (mDNS)
 *   - server.base_url's host
 *   - server.allowed_hosts: exact names, ".example.lan" for that name and
 *     everything under it, "*" for any name
 */
static gboolean
host_name_allowed(
	LrsConfig    *config,
	const gchar  *name
){
	const gchar *base_url = lrs_config_get_string(config, "server.base_url");
	const gchar * const *allowed = lrs_config_get_strv(config, "server.allowed_hosts");
	g_autofree gchar *machine = g_ascii_strdown(g_get_host_name(), -1);
	g_autofree gchar *machine_local = g_strconcat(machine, ".local", NULL);
	guint i;

	if (g_hostname_is_ip_address(name))
		return TRUE;
	if (g_strcmp0(name, "localhost") == 0 || g_str_has_suffix(name, ".localhost"))
		return TRUE;
	if (g_strcmp0(name, machine) == 0 || g_strcmp0(name, machine_local) == 0)
		return TRUE;
	if (base_url[0] != '\0') {
		g_autofree gchar *base_host = lrs_url_get_host(base_url);

		if (base_host != NULL && g_ascii_strcasecmp(base_host, name) == 0)
			return TRUE;
	}
	for (i = 0; allowed[i] != NULL; i++) {
		const gchar *entry = allowed[i];

		if (g_strcmp0(entry, "*") == 0 || g_ascii_strcasecmp(entry, name) == 0)
			return TRUE;
		if (entry[0] == '.' &&
		    (g_ascii_strcasecmp(entry + 1, name) == 0 ||
		     (strlen(name) > strlen(entry) &&
		      g_ascii_strcasecmp(name + strlen(name) - strlen(entry), entry) == 0)))
			return TRUE;
	}
	return FALSE;
}

/*
 * Splits a Host header into its host part: lower case, without the port,
 * the brackets of an IPv6 literal, or a trailing root dot.
 */
static gchar *
host_header_name(
	const gchar  *host
){
	g_autofree gchar *name = NULL;
	const gchar *colon;
	gsize len;

	if (host[0] == '[') {
		const gchar *end = strchr(host, ']');

		if (end == NULL)
			return NULL;
		name = g_strndup(host + 1, (gsize)(end - host - 1));
	} else {
		colon = strchr(host, ':');
		/* a bare IPv6 address has several colons and no port */
		if (colon != NULL && strchr(colon + 1, ':') == NULL)
			name = g_strndup(host, (gsize)(colon - host));
		else
			name = g_strdup(host);
	}
	len = strlen(name);
	if (len > 0 && name[len - 1] == '.')
		name[len - 1] = '\0';
	return g_ascii_strdown(name, -1);
}

/*
 * 1b. the Host check. A private instance has no login, so a page on any
 * site could otherwise rebind its own name to 127.0.0.1 and read this
 * instance as same-origin (saved queries and their feed keys, private
 * engines, the personal index). Names that cannot be rebound pass;
 * anything else gets 421. A public instance answers to any name.
 */
static void
host_middleware(
	HtmxContext         *context,
	HtmxMiddlewareNext   next,
	gpointer             next_data,
	gpointer             user_data
){
	WebApp *app = user_data;
	LrsConfig *config = web_app_config(app);
	HtmxRequest *request = htmx_context_get_request(context);
	const gchar *host = soup_message_headers_get_one(
		soup_server_message_get_request_headers(htmx_request_get_message(request)), "Host");
	g_autofree gchar *name = NULL;

	/* HTTP/1.0 clients may send no Host; browsers always do */
	if (lrs_config_get_bool(config, "server.public") || host == NULL || host[0] == '\0') {
		next(context, next_data);
		return;
	}
	name = host_header_name(host);
	if (name != NULL && name[0] != '\0' && host_name_allowed(config, name)) {
		next(context, next_data);
		return;
	}
	g_message("refused a request for host '%s' (not in server.allowed_hosts)", host);
	set_error(context, request, app, 421, "misdirected",
	          "this instance does not answer to that host name; add it to server.allowed_hosts");
}

/* 2. CORS for the API, including preflight */
static void
cors_middleware(
	HtmxContext         *context,
	HtmxMiddlewareNext   next,
	gpointer             next_data,
	gpointer             user_data
){
	WebApp *app = user_data;
	HtmxRequest *request = htmx_context_get_request(context);
	SoupServerMessage *msg = htmx_request_get_message(request);
	SoupMessageHeaders *in = soup_server_message_get_request_headers(msg);
	SoupMessageHeaders *out = soup_server_message_get_response_headers(msg);
	const gchar *origin = soup_message_headers_get_one(in, "Origin");
	const gchar * const *allowed = lrs_config_get_strv(web_app_config(app), "api.cors_origins");
	gboolean preflight = g_strcmp0(soup_server_message_get_method(msg), "OPTIONS") == 0;

	if (!is_api_request(request) || origin == NULL) {
		if (preflight) {
			HtmxResponse *response = htmx_response_new();

			htmx_response_set_status(response, 204);
			htmx_context_set_response(context, response);
			return;
		}
		next(context, next_data);
		return;
	}
	if (g_strv_contains(allowed, "*") || g_strv_contains(allowed, origin)) {
		soup_message_headers_replace(out, "Access-Control-Allow-Origin",
		                             g_strv_contains(allowed, "*") ? "*" : origin);
		soup_message_headers_append(out, "Vary", "Origin");
		if (preflight) {
			HtmxResponse *response = htmx_response_new();

			soup_message_headers_replace(out, "Access-Control-Allow-Methods", "GET, OPTIONS");
			soup_message_headers_replace(out, "Access-Control-Allow-Headers",
			                             "Authorization, Content-Type");
			soup_message_headers_replace(out, "Access-Control-Max-Age", "600");
			htmx_response_set_status(response, 204);
			htmx_context_set_response(context, response);
			return;
		}
	} else if (preflight) {
		set_error(context, request, app, 403, "forbidden", "origin not allowed");
		return;
	}
	next(context, next_data);
}

/* Constant-time token comparison against every configured token. */
static gboolean
token_valid(
	const gchar * const  *tokens,
	const gchar          *presented
){
	gboolean match = FALSE;
	guint i;

	if (presented == NULL || presented[0] == '\0')
		return FALSE;
	for (i = 0; tokens[i] != NULL; i++) {
		gsize len = strlen(tokens[i]);
		guint8 diff = 0;
		gsize j;

		if (len != strlen(presented) || len == 0)
			continue;
		for (j = 0; j < len; j++)
			diff |= (guint8)(tokens[i][j] ^ presented[j]);
		match = match || diff == 0;
	}
	return match;
}

/* 3. the API gate */
static void
auth_middleware(
	HtmxContext         *context,
	HtmxMiddlewareNext   next,
	gpointer             next_data,
	gpointer             user_data
){
	WebApp *app = user_data;
	LrsConfig *config = web_app_config(app);
	HtmxRequest *request = htmx_context_get_request(context);
	const gchar *path = htmx_request_get_path(request);
	const gchar * const *tokens = lrs_config_get_strv(config, "api.tokens");
	const gchar *auth;
	gboolean needs_token;

	if (!is_api_request(request)) {
		next(context, next_data);
		return;
	}
	if (!lrs_config_get_bool(config, "api.enabled")) {
		set_error(context, request, app, 404, "not_found", "the API is disabled on this instance");
		return;
	}
	needs_token = lrs_config_get_bool(config, "api.require_token") ||
	              g_strcmp0(path, "/api/v1/config") == 0;
	if (!needs_token) {
		next(context, next_data);
		return;
	}
	if (tokens[0] == NULL) {
		set_error(context, request, app, 403, "forbidden",
		          "this endpoint needs api.tokens to be configured");
		return;
	}
	auth = soup_message_headers_get_one(
		soup_server_message_get_request_headers(htmx_request_get_message(request)), "Authorization");
	if (auth == NULL || !g_str_has_prefix(auth, "Bearer ")) {
		soup_message_headers_replace(
			soup_server_message_get_response_headers(htmx_request_get_message(request)),
			"WWW-Authenticate", "Bearer");
		set_error(context, request, app, 401, "unauthorized", "missing bearer token");
		return;
	}
	if (!token_valid(tokens, auth + 7)) {
		set_error(context, request, app, 403, "forbidden", "invalid token");
		return;
	}
	next(context, next_data);
}

/* 4. rate limiting */
static void
rate_middleware(
	HtmxContext         *context,
	HtmxMiddlewareNext   next,
	gpointer             next_data,
	gpointer             user_data
){
	WebApp *app = user_data;
	LrsConfig *config = web_app_config(app);
	HtmxRequest *request = htmx_context_get_request(context);
	const gchar *path = htmx_request_get_path(request);
	HtmxRateLimiter *limiter = NULL;
	g_autofree gchar *client = NULL;

	if (!lrs_config_get_bool(config, "rate_limit.enabled") &&
	    !lrs_config_get_bool(config, "server.public")) {
		next(context, next_data);
		return;
	}
	if (g_strcmp0(path, "/query") == 0 || g_strcmp0(path, "/api/v1/query") == 0 ||
	    g_strcmp0(path, "/api/v1/research") == 0 ||
	    g_strcmp0(path, "/read") == 0 || g_strcmp0(path, "/api/v1/read") == 0 ||
	    g_str_has_prefix(path, "/feeds/") ||
	    ((g_strcmp0(path, "/saved") == 0 || g_strcmp0(path, "/api/v1/saved") == 0) &&
	     htmx_request_get_method(request) == HTMX_METHOD_POST))
		limiter = app->limit_query; /* a query (or a feed, a save, a read) may run searches, model calls, page reads */
	else if (is_api_request(request))
		limiter = app->limit_api;
	else if (g_strcmp0(path, "/search") == 0 || g_strcmp0(path, "/autocomplete") == 0 ||
	         g_strcmp0(path, "/wiki") == 0)
		limiter = app->limit_search;
	else if (g_str_has_prefix(path, "/x/") && htmx_request_get_method(request) == HTMX_METHOD_POST)
		limiter = app->limit_search; /* module actions; their polls (GET) are not limited here */
	else if (g_strcmp0(path, "/proxy") == 0)
		limiter = app->limit_proxy;
	if (limiter == NULL) {
		next(context, next_data);
		return;
	}
	client = web_client_address(app, request);
	if (!htmx_rate_limiter_allow(limiter, client)) {
		soup_message_headers_replace(
			soup_server_message_get_response_headers(htmx_request_get_message(request)),
			"Retry-After", "60");
		set_error(context, request, app, 429, "rate_limited",
		          "too many requests from this address; try again in a minute");
		return;
	}
	next(context, next_data);
}

static HtmxRateLimiter *
new_limiter(
	gint64  per_minute
){
	return htmx_rate_limiter_new((guint)per_minute, (gdouble)per_minute / 60.0);
}

static gboolean
sweep_cache(
	gpointer  user_data
){
	WebApp *app = user_data;
	LrsConfig *config = web_app_config(app);
	LrsCache *cache = lrs_context_get_cache(app->context);
	gint64 max_age;
	guint removed;

	if (cache == NULL)
		return G_SOURCE_CONTINUE;
	max_age = MAX(lrs_config_get_int(config, "cache.ttl_search"),
	              MAX(lrs_config_get_int(config, "cache.ttl_infobox"),
	                  lrs_config_get_int(config, "cache.ttl_media")));
	removed = lrs_cache_sweep(cache, max_age);
	if (removed > 0)
		g_debug("cache sweep removed %u entries", removed);
	return G_SOURCE_CONTINUE;
}

/**
 * web_app_new:
 * @config: the effective configuration
 * @config_path: (nullable): the --config file, kept for reload
 * @overrides: (nullable) (array zero-terminated=1): --set pairs, kept for reload
 * @flags: context flags
 * @error: return location for a #GError
 *
 * Builds the context, the search service, the server and its routes.
 *
 * Returns: (transfer full) (nullable): the application
 */
WebApp *
web_app_new(
	LrsConfig        *config,
	const gchar      *config_path,
	gchar           **overrides,
	LrsContextFlags   flags,
	GError          **error
){
	WebApp *app;
	HtmxRouter *router;

	app = g_new0(WebApp, 1);
	app->context = lrs_context_new(config, NULL, flags, error);
	if (app->context == NULL) {
		g_free(app);
		return NULL;
	}
	app->config_path = g_strdup(config_path);
	app->overrides = g_strdupv(overrides);
	app->flags = flags;
	app->service = lrs_search_service_new(app->context);
	app->themes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	app->feed_cache = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, web_feed_cache_free);
	app->proxy_inflight = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                            (GDestroyNotify)g_ptr_array_unref);
	app->started = g_get_monotonic_time();
	app->limit_search = new_limiter(lrs_config_get_int(config, "rate_limit.search_per_minute"));
	app->limit_api = new_limiter(lrs_config_get_int(config, "rate_limit.api_per_minute"));
	app->limit_proxy = new_limiter(lrs_config_get_int(config, "rate_limit.proxy_per_minute"));
	app->limit_query = new_limiter(lrs_config_get_int(config, "rate_limit.query_per_minute"));
	web_themes_load(app);

	app->server = htmx_server_new();
	htmx_server_use(app->server, security_middleware, app, NULL);
	htmx_server_use(app->server, host_middleware, app, NULL);
	htmx_server_use(app->server, cors_middleware, app, NULL);
	htmx_server_use(app->server, auth_middleware, app, NULL);
	htmx_server_use(app->server, rate_middleware, app, NULL);

	router = htmx_server_get_router(app->server);
	web_static_register(app, router);
	web_query_register(app, router);   /* before the API's catch-all */
	web_research_register(app, router); /* so is /api/v1/research */
	web_read_register(app, router);     /* and /api/v1/read */
	web_wiki_register(app, router);
	web_saved_register(app, router);   /* so is /api/v1/saved */
	web_api_register(app, router);
	web_proxy_register(app, router);
	web_pages_register(app, router);
	web_help_register(app, router);
	web_ext_register(app, router);

	app->sweep_source = g_timeout_add_seconds(600, sweep_cache, app);
	return app;
}

/**
 * web_app_listen:
 * @app: the application
 * @host: address to bind
 * @port: port, 0 for an ephemeral one (tests)
 * @error: return location for a #GError
 *
 * Returns: %TRUE when listening
 */
gboolean
web_app_listen(
	WebApp       *app,
	const gchar  *host,
	guint16       port,
	GError      **error
){
	return htmx_server_listen_on(app->server, host, port, error);
}

/**
 * web_app_reload:
 * @app: the application
 * @error: return location for a #GError
 *
 * Re-reads the configuration and builds a new context, keeping engine
 * health and the cache. On any error the running context is untouched.
 * Keys that need a restart are logged.
 *
 * Returns: %TRUE when the new configuration is live
 */
gboolean
web_app_reload(
	WebApp   *app,
	GError  **error
){
	g_autoptr(LrsConfig) config = NULL;
	g_auto(GStrv) restart = NULL;
	LrsContext *context;
	guint i;

	config = lrs_context_load_config(app->config_path, (const gchar * const *)app->overrides, error);
	if (config == NULL)
		return FALSE;
	context = lrs_context_new(config, app->context, app->flags, error);
	if (context == NULL)
		return FALSE;

	restart = lrs_config_diff_restart_keys(web_app_config(app), config);
	for (i = 0; restart[i] != NULL; i++)
		g_message("reload: %s changed; restart libresearchd to apply it", restart[i]);

	/* in-flight searches keep references to the old context and service */
	g_object_unref(app->service);
	g_object_unref(app->context);
	app->context = context;
	app->service = lrs_search_service_new(app->context);
	web_themes_load(app);
	g_message("configuration reloaded");
	return TRUE;
}

/**
 * web_app_free:
 * @app: (transfer full): the application
 *
 * Stops the server and frees everything.
 */
void
web_app_free(
	WebApp  *app
){
	if (app == NULL)
		return;
	if (app->sweep_source != 0)
		g_source_remove(app->sweep_source);
	if (app->server != NULL) {
		htmx_server_stop(app->server);
		g_object_unref(app->server);
	}
	g_clear_object(&app->limit_search);
	g_clear_object(&app->limit_api);
	g_clear_object(&app->limit_proxy);
	g_clear_object(&app->limit_query);
	g_clear_object(&app->service);
	g_clear_object(&app->context);
	g_hash_table_unref(app->themes);
	g_hash_table_unref(app->proxy_inflight);
	g_hash_table_unref(app->feed_cache);
	g_free(app->themes_css);
	g_free(app->asset_version);
	g_free(app->config_path);
	g_strfreev(app->overrides);
	g_free(app);
}
