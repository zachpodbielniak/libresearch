/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* web-util.c - request parsing, preferences and response helpers */

#include "web-app.h"

#include <stdio.h>
#include <string.h>

#define PREFS_COOKIE "lrs_prefs"
#define MAX_LIST_ITEMS (64)

/* ------------------------------------------------------------------------ */
/* Cookies and preferences                                                  */
/* ------------------------------------------------------------------------ */

/**
 * web_cookie:
 * @request: the request
 * @name: a cookie name
 *
 * Parses the Cookie header once per request (cached on the request).
 *
 * Returns: (transfer none) (nullable): the cookie value
 */
const gchar *
web_cookie(
	HtmxRequest  *request,
	const gchar  *name
){
	GHashTable *cookies = g_object_get_data(G_OBJECT(request), "lrs-cookies");

	if (cookies == NULL) {
		SoupServerMessage *msg = htmx_request_get_message(request);
		const gchar *header = soup_message_headers_get_one(
			soup_server_message_get_request_headers(msg), "Cookie");

		cookies = header != NULL ? htmx_cookie_parse_request(header) :
			g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
		g_object_set_data_full(G_OBJECT(request), "lrs-cookies", cookies,
		                       (GDestroyNotify)g_hash_table_unref);
	}
	return g_hash_table_lookup(cookies, name);
}

/**
 * web_prefs_free:
 * @prefs: (transfer full): preferences
 *
 * Frees preferences.
 */
void
web_prefs_free(
	WebPrefs  *prefs
){
	if (prefs == NULL)
		return;
	g_free(prefs->theme);
	g_free(prefs->accent);
	g_free(prefs->language);
	g_strfreev(prefs->disabled_engines);
	g_strfreev(prefs->blocked);
	g_free(prefs);
}

/* Splits "a,b,c" keeping only well-formed ids or domains. */
static gchar **
parse_list(
	const gchar  *text,
	gboolean      domains
){
	g_auto(GStrv) parts = NULL;
	GPtrArray *out = g_ptr_array_new();
	guint i;

	if (text != NULL && text[0] != '\0') {
		parts = g_strsplit_set(text, ",\n\r ", -1);
		for (i = 0; parts[i] != NULL && out->len < MAX_LIST_ITEMS; i++) {
			gchar *item;

			if (parts[i][0] == '\0')
				continue;
			if (domains) {
				item = lrs_lens_normalize_domain(parts[i]);
			} else {
				const gchar *p;
				gboolean ok = strlen(parts[i]) <= 64;

				for (p = parts[i]; ok && *p != '\0'; p++)
					ok = g_ascii_isalnum(*p) || *p == '-' || *p == '_';
				item = ok ? g_strdup(parts[i]) : NULL;
			}
			if (item != NULL)
				g_ptr_array_add(out, item);
		}
	}
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(out, FALSE);
}

static const gchar * const accents[] = {
	"rosewater", "flamingo", "pink", "mauve", "red", "maroon", "peach", "yellow",
	"green", "teal", "sky", "sapphire", "blue", "lavender", NULL
};

/**
 * web_prefs_from_request:
 * @app: the application
 * @request: the request
 *
 * Instance defaults overlaid with the visitor's cookie; invalid cookie
 * values are ignored, never trusted.
 *
 * Returns: (transfer full): the preferences
 */
WebPrefs *
web_prefs_from_request(
	WebApp       *app,
	HtmxRequest  *request
){
	LrsConfig *config = web_app_config(app);
	WebPrefs *prefs = g_new0(WebPrefs, 1);
	const gchar *cookie = web_cookie(request, PREFS_COOKIE);
	g_autoptr(GHashTable) values = NULL;
	const gchar *v;

	prefs->theme = g_strdup(lrs_config_get_string(config, "ui.theme"));
	prefs->accent = g_strdup(lrs_config_get_string(config, "ui.accent"));
	(void)lrs_category_from_string(lrs_config_get_string(config, "search.default_category"),
	                               &prefs->category);
	(void)lrs_safesearch_from_string(lrs_config_get_string(config, "search.safesearch"),
	                                 &prefs->safesearch);
	prefs->new_tab = lrs_config_get_bool(config, "ui.open_in_new_tab");
	prefs->infinite = lrs_config_get_bool(config, "ui.infinite_scroll");
	prefs->autocomplete = g_strcmp0(lrs_config_get_string(config, "search.autocomplete"), "none") != 0;
	prefs->image_proxy = lrs_config_get_bool(config, "ui.image_proxy");
	prefs->archive_links = lrs_config_get_bool(config, "archive.links");

	if (cookie != NULL && strlen(cookie) < 4096)
		values = g_uri_parse_params(cookie, -1, "&", G_URI_PARAMS_WWW_FORM, NULL);
	if (values != NULL) {
		if ((v = g_hash_table_lookup(values, "theme")) != NULL && web_theme_exists(app, v)) {
			g_free(prefs->theme);
			prefs->theme = g_strdup(v);
		}
		if ((v = g_hash_table_lookup(values, "accent")) != NULL && g_strv_contains(accents, v)) {
			g_free(prefs->accent);
			prefs->accent = g_strdup(v);
		}
		if ((v = g_hash_table_lookup(values, "cat")) != NULL)
			(void)lrs_category_from_string(v, &prefs->category);
		if ((v = g_hash_table_lookup(values, "safe")) != NULL)
			(void)lrs_safesearch_from_string(v, &prefs->safesearch);
		if ((v = g_hash_table_lookup(values, "lang")) != NULL && v[0] != '\0' && strlen(v) <= 16) {
			g_autoptr(LrsQuery) probe = lrs_query_new("probe");

			lrs_query_set_language(probe, v);
			if (lrs_query_validate(probe, NULL))
				prefs->language = g_strdup(v);
		}
		if ((v = g_hash_table_lookup(values, "tab")) != NULL)
			prefs->new_tab = g_strcmp0(v, "1") == 0;
		if ((v = g_hash_table_lookup(values, "inf")) != NULL)
			prefs->infinite = g_strcmp0(v, "1") == 0;
		if ((v = g_hash_table_lookup(values, "ac")) != NULL)
			prefs->autocomplete = prefs->autocomplete && g_strcmp0(v, "1") == 0;
		if ((v = g_hash_table_lookup(values, "px")) != NULL)
			prefs->image_proxy = g_strcmp0(v, "1") == 0;
		if ((v = g_hash_table_lookup(values, "arc")) != NULL)
			prefs->archive_links = g_strcmp0(v, "1") == 0;
		prefs->disabled_engines = parse_list(g_hash_table_lookup(values, "off"), FALSE);
		prefs->blocked = parse_list(g_hash_table_lookup(values, "block"), TRUE);
	}
	if (prefs->disabled_engines == NULL)
		prefs->disabled_engines = g_new0(gchar *, 1);
	if (prefs->blocked == NULL)
		prefs->blocked = g_new0(gchar *, 1);
	/* a public instance always proxies images: visitors' IPs stay private */
	if (lrs_config_get_bool(config, "server.public"))
		prefs->image_proxy = TRUE;
	return prefs;
}

static void
append_pair(
	GString      *out,
	const gchar  *key,
	const gchar  *value
){
	g_autofree gchar *escaped = g_uri_escape_string(value != NULL ? value : "", NULL, FALSE);

	g_string_append_printf(out, "%s%s=%s", out->len > 0 ? "&" : "", key, escaped);
}

/**
 * web_prefs_to_cookie_value:
 * @prefs: preferences
 *
 * Returns: (transfer full): the "lrs_prefs" cookie value
 */
gchar *
web_prefs_to_cookie_value(
	const WebPrefs  *prefs
){
	GString *out = g_string_new(NULL);
	g_autofree gchar *off = g_strjoinv(",", prefs->disabled_engines);
	g_autofree gchar *block = g_strjoinv(",", prefs->blocked);

	append_pair(out, "theme", prefs->theme);
	append_pair(out, "accent", prefs->accent);
	append_pair(out, "cat", lrs_category_to_string(prefs->category));
	append_pair(out, "safe", lrs_safesearch_to_string(prefs->safesearch));
	append_pair(out, "lang", prefs->language);
	append_pair(out, "tab", prefs->new_tab ? "1" : "0");
	append_pair(out, "inf", prefs->infinite ? "1" : "0");
	append_pair(out, "ac", prefs->autocomplete ? "1" : "0");
	append_pair(out, "px", prefs->image_proxy ? "1" : "0");
	append_pair(out, "arc", prefs->archive_links ? "1" : "0");
	append_pair(out, "off", off);
	append_pair(out, "block", block);
	return g_string_free(out, FALSE);
}

/* ------------------------------------------------------------------------ */
/* Queries                                                                  */
/* ------------------------------------------------------------------------ */

static const gchar *
param(
	HtmxRequest  *request,
	const gchar  *name
){
	const gchar *v = htmx_request_get_query_param(request, name);

	if (v == NULL && htmx_request_get_method(request) == HTMX_METHOD_POST)
		v = htmx_request_get_form_value(request, name);
	return v;
}

static gboolean
parse_uint_param(
	const gchar  *text,
	guint        *out,
	guint         max,
	const gchar  *name,
	GError      **error
){
	guint64 n;

	if (text == NULL || text[0] == '\0')
		return TRUE;
	if (!g_ascii_string_to_unsigned(text, 10, 1, max, &n, NULL)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT,
		            "%s must be an integer between 1 and %u", name, max);
		return FALSE;
	}
	*out = (guint)n;
	return TRUE;
}

/**
 * web_query_from_request:
 * @app: the application
 * @request: the request
 * @prefs: the visitor's preferences
 * @html: a page request (its page parameter is "p")
 * @error: return location for a #GError
 *
 * Builds the query from parameters shared by pages, the REST API and the
 * SearXNG endpoint: q, category (or categories), p/page/pageno, limit,
 * engines, lang/language, safesearch, time_range, nocache, infobox.
 * Values are validated here; the search service validates again.
 *
 * Returns: (transfer full) (nullable): the query
 */
static LrsQuery *
query_from_request(
	WebApp        *app,
	HtmxRequest   *request,
	WebPrefs      *prefs,
	gboolean       html,
	gboolean       require_q,
	GError       **error
);

LrsQuery *
web_query_from_request(
	WebApp        *app,
	HtmxRequest   *request,
	WebPrefs      *prefs,
	gboolean       html,
	GError       **error
){
	return query_from_request(app, request, prefs, html, TRUE, error);
}

/**
 * web_query_defaults_from_request:
 * @app: the application
 * @request: the request
 * @prefs: the visitor's preferences
 * @error: return location for a #GError
 *
 * Like web_query_from_request() without a query text: the search
 * parameters of a request that carries its LQL elsewhere (a saved query's
 * feed), as the defaults of every search the query runs.
 *
 * Returns: (transfer full) (nullable): the query; its text is a
 *   placeholder that no search uses
 */
LrsQuery *
web_query_defaults_from_request(
	WebApp        *app,
	HtmxRequest   *request,
	WebPrefs      *prefs,
	GError       **error
){
	return query_from_request(app, request, prefs, FALSE, FALSE, error);
}

static LrsQuery *
query_from_request(
	WebApp        *app,
	HtmxRequest   *request,
	WebPrefs      *prefs,
	gboolean       html,
	gboolean       require_q,
	GError       **error
){
	g_autoptr(LrsQuery) query = NULL;
	const gchar *q = param(request, "q");
	const gchar *v;
	guint page = 1;
	guint limit = 0;

	(void)app;
	if (require_q && (q == NULL || q[0] == '\0')) {
		g_set_error_literal(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT,
		                    "missing query parameter 'q'");
		return NULL;
	}
	/* the defaults' own text is never searched (every search of an LQL
	 * query names its text), but it must pass lrs_query_validate() */
	query = lrs_query_new(q != NULL && q[0] != '\0' ? q : "lql");
	query->category = prefs->category;
	query->safesearch = prefs->safesearch;
	lrs_query_set_language(query, prefs->language);

	v = param(request, "category");
	if (v == NULL)
		v = param(request, "categories");
	if (v != NULL && v[0] != '\0') {
		g_autofree gchar *first = g_strndup(v, strcspn(v, ","));

		if (!lrs_category_from_string(first, &query->category)) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT, "unknown category '%s'", first);
			return NULL;
		}
	}

	v = html ? param(request, "p") : NULL;
	if (v == NULL)
		v = param(request, "page");
	if (v == NULL)
		v = param(request, "pageno");
	if (!parse_uint_param(v, &page, LRS_QUERY_MAX_PAGE, "page", error) ||
	    !parse_uint_param(param(request, "limit"), &limit, 100, "limit", error))
		return NULL;
	query->page = page;
	query->limit = limit;

	if ((v = param(request, "engines")) != NULL && v[0] != '\0') {
		g_auto(GStrv) ids = parse_list(v, FALSE);

		if (ids[0] == NULL) {
			g_set_error_literal(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT, "invalid engine list");
			return NULL;
		}
		lrs_query_set_engines(query, (const gchar * const *)ids);
	}
	lrs_query_set_disabled_engines(query, (const gchar * const *)prefs->disabled_engines);

	v = param(request, "lang");
	if (v == NULL)
		v = param(request, "language");
	if (v != NULL && v[0] != '\0' && g_strcmp0(v, "all") != 0 && g_strcmp0(v, "auto") != 0)
		lrs_query_set_language(query, v);

	if ((v = param(request, "safesearch")) != NULL && v[0] != '\0' &&
	    !lrs_safesearch_from_string(v, &query->safesearch)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT, "invalid safesearch '%s'", v);
		return NULL;
	}
	if ((v = param(request, "time_range")) != NULL && !lrs_time_range_from_string(v, &query->time_range)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT, "invalid time_range '%s'", v);
		return NULL;
	}
	query->no_cache = g_strcmp0(param(request, "nocache"), "1") == 0;
	if (g_strcmp0(param(request, "infobox"), "0") == 0)
		query->infoboxes = FALSE;

	if (!lrs_query_validate(query, error))
		return NULL;
	return g_steal_pointer(&query);
}

/**
 * web_lens_for:
 * @app: the application
 * @prefs: the visitor's preferences
 *
 * Returns: (transfer full): the instance lens plus the visitor's blocks
 */
LrsLens *
web_lens_for(
	WebApp    *app,
	WebPrefs  *prefs
){
	LrsLens *lens = lrs_lens_copy(lrs_context_get_lens(app->context));
	guint i;

	for (i = 0; prefs->blocked != NULL && prefs->blocked[i] != NULL; i++)
		(void)lrs_lens_add_block(lens, prefs->blocked[i]);
	return lens;
}

/* ------------------------------------------------------------------------ */
/* Request facts                                                            */
/* ------------------------------------------------------------------------ */

/**
 * web_client_address:
 * @app: the application
 * @request: the request
 *
 * Returns: (transfer full): the client address, honouring X-Forwarded-For
 *   only from server.trusted_proxies
 */
gchar *
web_client_address(
	WebApp       *app,
	HtmxRequest  *request
){
	SoupServerMessage *msg = htmx_request_get_message(request);
	const gchar *peer = soup_server_message_get_remote_host(msg);
	const gchar *xff = soup_message_headers_get_one(soup_server_message_get_request_headers(msg),
	                                                "X-Forwarded-For");

	if (peer == NULL)
		return g_strdup("unknown");
	return lrs_ip_resolve_client(peer, xff,
	                             lrs_config_get_strv(web_app_config(app), "server.trusted_proxies"));
}

static gboolean
host_is_sane(
	const gchar  *host
){
	const gchar *p;

	if (host == NULL || host[0] == '\0' || strlen(host) > 255)
		return FALSE;
	for (p = host; *p != '\0'; p++) {
		if (!g_ascii_isalnum(*p) && strchr(".-:[]_", *p) == NULL)
			return FALSE;
	}
	return TRUE;
}

/**
 * web_base_url:
 * @app: the application
 * @request: the request
 *
 * server.base_url when configured; otherwise derived from the Host header
 * (validated) and, behind a trusted proxy, X-Forwarded-Proto.
 *
 * Returns: (transfer full): e.g. "https://search.example.org"
 */
gchar *
web_base_url(
	WebApp       *app,
	HtmxRequest  *request
){
	LrsConfig *config = web_app_config(app);
	const gchar *configured = lrs_config_get_string(config, "server.base_url");
	SoupServerMessage *msg = htmx_request_get_message(request);
	SoupMessageHeaders *headers = soup_server_message_get_request_headers(msg);
	const gchar *host = soup_message_headers_get_one(headers, "Host");
	const gchar *proto = soup_message_headers_get_one(headers, "X-Forwarded-Proto");
	const gchar *peer = soup_server_message_get_remote_host(msg);
	g_autoptr(GInetAddress) peer_addr = peer != NULL ? g_inet_address_new_from_string(peer) : NULL;
	gboolean trusted;

	if (configured[0] != '\0') {
		gsize len = strlen(configured);

		return g_strndup(configured, configured[len - 1] == '/' ? len - 1 : len);
	}
	if (!host_is_sane(host))
		host = "localhost";
	trusted = peer_addr != NULL &&
		lrs_ip_in_cidrs(peer_addr, lrs_config_get_strv(config, "server.trusted_proxies"));
	if (!trusted || (g_strcmp0(proto, "https") != 0 && g_strcmp0(proto, "http") != 0))
		proto = "http";
	return g_strdup_printf("%s://%s", proto, host);
}

/* ------------------------------------------------------------------------ */
/* Escaping                                                                 */
/* ------------------------------------------------------------------------ */

/**
 * web_escape:
 * @text: (nullable): untrusted text
 *
 * Returns: (transfer full): HTML-escaped text, safe in text and quoted
 *   attributes
 */
gchar *
web_escape(
	const gchar  *text
){
	return lrs_text_escape_html(text);
}

/**
 * web_safe_url:
 * @url: (nullable): an untrusted URL
 *
 * Returns: (transfer full): the escaped URL when it is http(s), "#" for
 *   anything else (javascript:, data:, ...)
 */
gchar *
web_safe_url(
	const gchar  *url
){
	if (!lrs_url_is_http(url))
		return g_strdup("#");
	return lrs_text_escape_html(url);
}

/* shortest query word worth highlighting, in bytes */
#define HIGHLIGHT_MIN_TERM (2)

/* The words of @query worth highlighting: bangs (!w), operators (site:,
 * -excluded) and one-letter words are dropped; quotes are removed. */
static GPtrArray *
highlight_terms(
	const gchar  *query
){
	GPtrArray *terms = g_ptr_array_new_with_free_func(g_free);
	g_auto(GStrv) words = NULL;
	guint i;

	if (query == NULL)
		return terms;
	words = g_strsplit_set(query, " \t\n\r", -1);
	for (i = 0; words[i] != NULL; i++) {
		gchar *word = g_strdelimit(words[i], "\"", ' ');

		g_strstrip(word);
		if (strlen(word) < HIGHLIGHT_MIN_TERM || word[0] == '!' || word[0] == '-' || strchr(word, ':') != NULL)
			continue;
		g_ptr_array_add(terms, g_strdup(word));
	}
	return terms;
}

/**
 * web_highlight:
 * @text: (nullable): untrusted text, such as a result snippet
 * @query: (nullable): the search query
 *
 * Escapes @text and wraps every occurrence of a query word in <mark>.
 * Matching ignores ASCII case; where two words match at one place the
 * longer wins. Only whole UTF-8 characters are matched, so the escaped
 * pieces never split a character.
 *
 * Returns: (transfer full): escaped HTML, safe as element content
 */
gchar *
web_highlight(
	const gchar  *text,
	const gchar  *query
){
	g_autoptr(GPtrArray) terms = highlight_terms(query);
	GString *out = g_string_new(NULL);
	const gchar *plain_start;
	const gchar *p;
	guint i;

	if (text == NULL)
		return g_string_free(out, FALSE);
	plain_start = text;
	p = text;
	while (*p != '\0') {
		gsize best = 0;

		/* the longest query word starting here */
		for (i = 0; i < terms->len; i++) {
			const gchar *term = g_ptr_array_index(terms, i);
			gsize len = strlen(term);

			if (len > best && g_ascii_strncasecmp(p, term, len) == 0)
				best = len;
		}
		if (best == 0) {
			p = g_utf8_next_char(p);
			continue;
		}
		/* flush the unmatched text before it, then the match */
		{
			g_autofree gchar *before = g_strndup(plain_start, (gsize)(p - plain_start));
			g_autofree gchar *match = g_strndup(p, best);
			g_autofree gchar *before_html = web_escape(before);
			g_autofree gchar *match_html = web_escape(match);

			g_string_append_printf(out, "%s<mark>%s</mark>", before_html, match_html);
		}
		p += best;
		plain_start = p;
	}
	{
		g_autofree gchar *rest = web_escape(plain_start);

		g_string_append(out, rest);
	}
	return g_string_free(out, FALSE);
}

/**
 * web_friendly_date:
 * @timestamp: (nullable): an ISO 8601 date or date-time from an engine
 *
 * Returns: (transfer full) (nullable): "Oct 17, 2026" for a parsable
 *   @timestamp, %NULL otherwise (show the raw text then)
 */
gchar *
web_friendly_date(
	const gchar  *timestamp
){
	static const gchar * const months[] = {
		"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
	};
	g_autoptr(GTimeZone) utc = g_time_zone_new_utc();
	g_autoptr(GDateTime) when = NULL;
	guint year;
	guint month;
	guint day;

	if (timestamp == NULL)
		return NULL;
	/* a full date-time; without an offset it is read as UTC */
	when = g_date_time_new_from_iso8601(timestamp, utc);
	if (when != NULL)
		return g_strdup_printf("%s %d, %d", months[g_date_time_get_month(when) - 1],
		                       g_date_time_get_day_of_month(when), g_date_time_get_year(when));
	/* a bare date */
	if (strlen(timestamp) == 10 && sscanf(timestamp, "%4u-%2u-%2u", &year, &month, &day) == 3 &&
	    g_date_valid_dmy((GDateDay)day, (GDateMonth)month, (GDateYear)year))
		return g_strdup_printf("%s %u, %u", months[month - 1], day, year);
	return NULL;
}

/**
 * web_proxy_url:
 * @url: an image URL
 *
 * Returns: (transfer full): the escaped "/proxy?url=..." URL, "" when @url
 *   is not http(s)
 */
gchar *
web_proxy_url(
	const gchar  *url
){
	g_autofree gchar *encoded = NULL;
	g_autofree gchar *raw = NULL;

	if (!lrs_url_is_http(url))
		return g_strdup("");
	encoded = g_uri_escape_string(url, NULL, FALSE);
	raw = g_strconcat("/proxy?url=", encoded, NULL);
	return lrs_text_escape_html(raw);
}

/* ------------------------------------------------------------------------ */
/* Responses                                                                */
/* ------------------------------------------------------------------------ */

/**
 * web_json_response:
 * @node: the document
 * @status: HTTP status
 *
 * Returns: (transfer full): an application/json response
 */
HtmxResponse *
web_json_response(
	JsonNode  *node,
	guint      status
){
	g_autofree gchar *text = lrs_json_to_string(node, FALSE);
	HtmxResponse *response = htmx_response_new_with_content(text);

	htmx_response_set_status(response, status);
	htmx_response_set_content_type(response, "application/json; charset=utf-8");
	htmx_response_add_header(response, "Cache-Control", "no-store");
	return response;
}

/**
 * web_json_error:
 * @status: HTTP status
 * @code: stable machine code
 * @message: human message
 *
 * Returns: (transfer full): `{"error": {...}}` with @status
 */
HtmxResponse *
web_json_error(
	guint         status,
	const gchar  *code,
	const gchar  *message
){
	g_autoptr(JsonBuilder) b = json_builder_new();
	g_autoptr(JsonNode) node = NULL;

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
	return web_json_response(node, status);
}

/**
 * web_status_for_error:
 * @error: an error
 *
 * Returns: the HTTP status for @error
 */
guint
web_status_for_error(
	const GError  *error
){
	if (error->domain != LRS_ERROR)
		return g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) ? 503 : 500;
	switch ((LrsError)error->code) {
	case LRS_ERROR_INVALID_ARGUMENT:
	case LRS_ERROR_NO_ENGINES:
		return 400;
	case LRS_ERROR_FORBIDDEN:
		return 403;
	case LRS_ERROR_NOT_FOUND:
		return 404;
	case LRS_ERROR_TOO_LARGE:
		return 413;
	case LRS_ERROR_TIMEOUT:
		return 504;
	case LRS_ERROR_NETWORK:
	case LRS_ERROR_HTTP:
	case LRS_ERROR_BLOCKED:
	case LRS_ERROR_ALL_ENGINES_FAILED:
	case LRS_ERROR_PARSE:
		return 502;
	default:
		return 500;
	}
}

/**
 * web_finish_message:
 * @message: a paused message
 * @status: HTTP status
 * @content_type: media type
 * @body: the body
 * @length: body length
 *
 * Completes a message an async handler paused, then unpauses it.
 */
void
web_finish_message(
	SoupServerMessage  *message,
	guint               status,
	const gchar        *content_type,
	const gchar        *body,
	gsize               length
){
	soup_server_message_set_status(message, status, NULL);
	soup_server_message_set_response(message, content_type, SOUP_MEMORY_COPY, body, length);
	soup_message_headers_replace(soup_server_message_get_response_headers(message),
	                             "Cache-Control", "no-store");
	soup_server_message_unpause(message);
}

/**
 * web_wants_json:
 * @request: the request
 *
 * Returns: %TRUE when the client prefers JSON over HTML
 */
gboolean
web_wants_json(
	HtmxRequest  *request
){
	const gchar *accept = soup_message_headers_get_one(
		soup_server_message_get_request_headers(htmx_request_get_message(request)), "Accept");

	return accept != NULL && strstr(accept, "application/json") != NULL &&
	       strstr(accept, "text/html") == NULL;
}
