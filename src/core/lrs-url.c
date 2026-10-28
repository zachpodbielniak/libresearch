/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-url.c - URL normalization, unwrapping and display helpers */

#include "core/lrs-url.h"

#include <string.h>

/* Query parameters that only exist to track clicks; dropped when
 * normalizing so the same page reached through two engines dedups. */
static const gchar * const tracking_params[] = {
	"fbclid", "gclid", "dclid", "msclkid", "yclid", "igshid", "mc_cid",
	"mc_eid", "_hsenc", "_hsmi", "ref_src", "ref_url", "spm", "si",
	NULL
};

static gboolean
is_tracking_param(
	const gchar  *name
){
	if (g_str_has_prefix(name, "utm_"))
		return TRUE;
	return g_strv_contains(tracking_params, name);
}

/**
 * lrs_url_is_http:
 * @url: (nullable): a URL
 *
 * Returns: %TRUE if @url is an absolute http or https URL with a host
 */
gboolean
lrs_url_is_http(
	const gchar  *url
){
	g_autoptr(GUri) uri = NULL;
	const gchar *scheme;
	const gchar *host;

	if (url == NULL)
		return FALSE;
	uri = g_uri_parse(url, G_URI_FLAGS_ENCODED, NULL);
	if (uri == NULL)
		return FALSE;
	scheme = g_uri_get_scheme(uri);
	host = g_uri_get_host(uri);
	return (g_ascii_strcasecmp(scheme, "http") == 0 ||
	        g_ascii_strcasecmp(scheme, "https") == 0) &&
	       host != NULL && host[0] != '\0';
}

static gint
compare_strings(
	gconstpointer  a,
	gconstpointer  b
){
	return g_strcmp0(*(const gchar * const *)a, *(const gchar * const *)b);
}

/**
 * lrs_url_normalize:
 * @url: a URL
 *
 * Produces the deduplication key for a result URL. The scheme is dropped
 * (http and https name the same page), the host is lowercased without a
 * leading "www.", default ports and fragments are removed, a trailing
 * slash is dropped, tracking parameters are stripped and the remaining
 * parameters are sorted. Unparseable input is returned lowercased.
 *
 * Returns: (transfer full): the normalized key
 */
gchar *
lrs_url_normalize(
	const gchar  *url
){
	g_autoptr(GUri) uri = NULL;
	g_autofree gchar *host = NULL;
	g_autoptr(GString) out = NULL;
	const gchar *scheme;
	const gchar *path;
	const gchar *query;
	gint port;
	gsize len;

	g_return_val_if_fail(url != NULL, NULL);

	uri = g_uri_parse(url, G_URI_FLAGS_ENCODED | G_URI_FLAGS_SCHEME_NORMALIZE, NULL);
	if (uri == NULL || g_uri_get_host(uri) == NULL)
		return g_ascii_strdown(url, -1);

	/* host: lowercase, strip "www." and any trailing dot */
	host = g_ascii_strdown(g_uri_get_host(uri), -1);
	len = strlen(host);
	if (len > 0 && host[len - 1] == '.')
		host[len - 1] = '\0';
	out = g_string_new(g_str_has_prefix(host, "www.") ? host + 4 : host);
	/* mobile mirrors are the same page: "m.example.org", "en.m.wikipedia.org" */
	if (g_str_has_prefix(out->str, "m.") || g_str_has_prefix(out->str, "mobile."))
		g_string_erase(out, 0, out->str[1] == '.' ? 2 : 7);
	else {
		gchar *mobile = strstr(out->str, ".m.");

		if (mobile != NULL && strchr(out->str, '.') == mobile)
			g_string_erase(out, mobile - out->str, 2);
	}

	/* keep only non-default ports */
	scheme = g_uri_get_scheme(uri);
	port = g_uri_get_port(uri);
	if (port > 0 &&
	    !(port == 80 && g_ascii_strcasecmp(scheme, "http") == 0) &&
	    !(port == 443 && g_ascii_strcasecmp(scheme, "https") == 0))
		g_string_append_printf(out, ":%d", port);

	/* path: "" and "/" are the same page; a trailing slash is dropped */
	path = g_uri_get_path(uri);
	if (path != NULL && path[0] != '\0' && strcmp(path, "/") != 0) {
		len = strlen(path);
		g_string_append_len(out, path,
		                    (gssize)(path[len - 1] == '/' ? len - 1 : len));
	}

	/* query: drop tracking parameters and sort the rest */
	query = g_uri_get_query(uri);
	if (query != NULL && query[0] != '\0') {
		g_auto(GStrv) pairs = g_strsplit(query, "&", -1);
		g_autoptr(GPtrArray) kept = g_ptr_array_new();
		guint i;

		for (i = 0; pairs[i] != NULL; i++) {
			g_autofree gchar *name = NULL;
			const gchar *eq;

			if (pairs[i][0] == '\0')
				continue;
			eq = strchr(pairs[i], '=');
			name = eq != NULL ? g_strndup(pairs[i], (gsize)(eq - pairs[i]))
			                  : g_strdup(pairs[i]);
			if (!is_tracking_param(name))
				g_ptr_array_add(kept, pairs[i]);
		}
		g_ptr_array_sort(kept, compare_strings);
		for (i = 0; i < kept->len; i++) {
			g_string_append_c(out, i == 0 ? '?' : '&');
			g_string_append(out, g_ptr_array_index(kept, i));
		}
	}

	return g_string_free(g_steal_pointer(&out), FALSE);
}

/**
 * lrs_url_get_host:
 * @url: a URL
 *
 * Returns: (transfer full) (nullable): the lowercased host, or %NULL
 */
gchar *
lrs_url_get_host(
	const gchar  *url
){
	g_autoptr(GUri) uri = NULL;

	if (url == NULL)
		return NULL;
	uri = g_uri_parse(url, G_URI_FLAGS_ENCODED, NULL);
	if (uri == NULL || g_uri_get_host(uri) == NULL || g_uri_get_host(uri)[0] == '\0')
		return NULL;
	return g_ascii_strdown(g_uri_get_host(uri), -1);
}

/**
 * lrs_url_display:
 * @url: a URL
 *
 * Builds a compact breadcrumb such as "example.org › docs › api" for
 * showing under a result title: host without "www.", then at most three
 * decoded path segments. No query string and no scheme.
 *
 * Returns: (transfer full): the display string
 */
gchar *
lrs_url_display(
	const gchar  *url
){
	g_autoptr(GUri) uri = NULL;
	g_autoptr(GString) out = NULL;
	g_auto(GStrv) segments = NULL;
	const gchar *host;
	guint shown;
	guint i;

	g_return_val_if_fail(url != NULL, NULL);

	uri = g_uri_parse(url, G_URI_FLAGS_ENCODED, NULL);
	if (uri == NULL || g_uri_get_host(uri) == NULL)
		return g_strdup(url);

	host = g_uri_get_host(uri);
	out = g_string_new(g_str_has_prefix(host, "www.") ? host + 4 : host);
	segments = g_strsplit(g_uri_get_path(uri), "/", -1);
	shown = 0;
	for (i = 0; segments[i] != NULL && shown < 3; i++) {
		g_autofree gchar *decoded = NULL;

		if (segments[i][0] == '\0')
			continue;
		decoded = g_uri_unescape_string(segments[i], NULL);
		if (decoded == NULL || !g_utf8_validate(decoded, -1, NULL)) {
			g_free(decoded);
			decoded = g_strdup(segments[i]);
		}
		g_string_append(out, " \xe2\x80\xba ");
		g_string_append(out, decoded);
		shown++;
	}
	if (segments[i] != NULL)
		g_string_append(out, " \xe2\x80\xba \xe2\x80\xa6");
	return g_string_free(g_steal_pointer(&out), FALSE);
}

/*
 * The archived page's address: http(s) only, without its fragment (archives
 * key snapshots by the URL a browser would request).
 */
static gchar *
archivable_url(
	const gchar  *base,
	const gchar  *url
){
	const gchar *hash;

	if (base == NULL || base[0] == '\0' || url == NULL || !lrs_url_is_http(url))
		return NULL;
	hash = strchr(url, '#');
	return hash != NULL ? g_strndup(url, (gsize)(hash - url)) : g_strdup(url);
}

/* @base without trailing slashes. */
static gchar *
trimmed_base(
	const gchar  *base
){
	gchar *out = g_strdup(base);
	gsize len = strlen(out);

	while (len > 0 && out[len - 1] == '/')
		out[--len] = '\0';
	return out;
}

/**
 * lrs_url_wayback:
 * @base: (nullable): the Wayback Machine, e.g. "https://web.archive.org"
 * @url: the page
 * @timestamp: (nullable): a snapshot time (YYYYMMDDhhmmss, possibly
 *   shortened, optionally with a modifier such as "id_"), or %NULL for the
 *   newest snapshot
 *
 * Builds a Wayback Machine link, "@base/web/[@timestamp/]@url".
 *
 * Returns: (transfer full) (nullable): the link, or %NULL when @base is
 *   empty or @url is not http(s)
 */
gchar *
lrs_url_wayback(
	const gchar  *base,
	const gchar  *url,
	const gchar  *timestamp
){
	g_autofree gchar *page = archivable_url(base, url);
	g_autofree gchar *root = NULL;

	if (page == NULL)
		return NULL;
	root = trimmed_base(base);
	if (timestamp != NULL && timestamp[0] != '\0')
		return g_strdup_printf("%s/web/%s/%s", root, timestamp, page);
	return g_strdup_printf("%s/web/%s", root, page);
}

/**
 * lrs_url_archive_today:
 * @base: (nullable): archive.today, e.g. "https://archive.ph"
 * @url: the page
 *
 * Builds an archive.today link to the newest snapshot, "@base/newest/@url".
 *
 * Returns: (transfer full) (nullable): the link, or %NULL when @base is
 *   empty or @url is not http(s)
 */
gchar *
lrs_url_archive_today(
	const gchar  *base,
	const gchar  *url
){
	g_autofree gchar *page = archivable_url(base, url);
	g_autofree gchar *root = NULL;

	if (page == NULL)
		return NULL;
	root = trimmed_base(base);
	return g_strdup_printf("%s/newest/%s", root, page);
}

/**
 * lrs_url_resolve:
 * @base: (nullable): the absolute URL a document was fetched from
 * @reference: a possibly relative reference
 *
 * Resolves @reference against @base, as a browser would for a link.
 * Protocol-relative references ("//host/path") become https.
 *
 * Returns: (transfer full) (nullable): the absolute URL, or %NULL
 */
gchar *
lrs_url_resolve(
	const gchar  *base,
	const gchar  *reference
){
	if (reference == NULL || reference[0] == '\0')
		return NULL;
	if (g_str_has_prefix(reference, "//"))
		return g_strconcat("https:", reference, NULL);
	if (base == NULL)
		return lrs_url_is_http(reference) ? g_strdup(reference) : NULL;
	return g_uri_resolve_relative(base, reference, G_URI_FLAGS_ENCODED, NULL);
}

/**
 * lrs_url_get_query_param:
 * @url: a URL
 * @name: a parameter name
 *
 * Returns: (transfer full) (nullable): the decoded value, or %NULL
 */
gchar *
lrs_url_get_query_param(
	const gchar  *url,
	const gchar  *name
){
	g_auto(GStrv) pairs = NULL;
	const gchar *query;
	const gchar *end;
	gsize name_len;
	guint i;

	if (url == NULL || name == NULL)
		return NULL;
	/*
	 * A tolerant scan rather than g_uri_parse_params(): tracker URLs such
	 * as Bing's "/ck/a?!&&p=..." contain empty and odd pairs that the
	 * strict parser rejects outright.
	 */
	query = strchr(url, '?');
	if (query == NULL)
		return NULL;
	query++;
	end = strchr(query, '#');
	{
		g_autofree gchar *q = end != NULL ? g_strndup(query, (gsize)(end - query)) : g_strdup(query);

		pairs = g_strsplit(q, "&", -1);
	}
	name_len = strlen(name);
	for (i = 0; pairs[i] != NULL; i++) {
		if (strncmp(pairs[i], name, name_len) == 0 && pairs[i][name_len] == '=') {
			g_autofree gchar *raw = g_strdup(pairs[i] + name_len + 1);

			g_strdelimit(raw, "+", ' ');
			return g_uri_unescape_string(raw, NULL);
		}
	}
	return NULL;
}

/*
 * Bing click-tracking links carry the target as "u=a1<base64url>". The
 * "a1" prefix is a version marker; the rest is unpadded base64url.
 */
static gchar *
decode_bing_target(
	const gchar  *value
){
	g_autoptr(GString) b64 = NULL;
	g_autofree guchar *decoded = NULL;
	gsize decoded_len;
	gsize i;

	if (value == NULL || !g_str_has_prefix(value, "a1"))
		return NULL;
	b64 = g_string_new(value + 2);
	for (i = 0; i < b64->len; i++) {
		if (b64->str[i] == '-')
			b64->str[i] = '+';
		else if (b64->str[i] == '_')
			b64->str[i] = '/';
	}
	while (b64->len % 4 != 0)
		g_string_append_c(b64, '=');
	decoded = g_base64_decode(b64->str, &decoded_len);
	if (decoded == NULL || decoded_len == 0)
		return NULL;
	{
		gchar *text = g_strndup((const gchar *)decoded, decoded_len);

		if (!g_utf8_validate(text, -1, NULL) || !lrs_url_is_http(text)) {
			g_free(text);
			return NULL;
		}
		return text;
	}
}

/**
 * lrs_url_unwrap_known:
 * @url: a URL
 *
 * Unwraps the redirect links search engines put around results:
 * DuckDuckGo "/l/?uddg=", Yahoo "/RU=…/RK=", Bing "/ck/a?…&u=a1…",
 * Google "/url?q=" and Bing news "apiclick.aspx?url=". Anything else is
 * returned unchanged. The result is only used if it is an http(s) URL.
 *
 * Returns: (transfer full): the target URL
 */
gchar *
lrs_url_unwrap_known(
	const gchar  *url
){
	g_autofree gchar *host = NULL;
	gchar *target;
	const gchar *ru;

	g_return_val_if_fail(url != NULL, NULL);

	/* protocol-relative wrappers ("//duckduckgo.com/l/?uddg=") */
	if (g_str_has_prefix(url, "//")) {
		g_autofree gchar *absolute = g_strconcat("https:", url, NULL);

		return lrs_url_unwrap_known(absolute);
	}

	host = lrs_url_get_host(url);
	if (host == NULL) {
		/* DDG lite uses scheme-relative or path-only "/l/?uddg=" links */
		if (strstr(url, "uddg=") != NULL) {
			g_autofree gchar *absolute = g_strconcat("https://duckduckgo.com", url, NULL);

			target = lrs_url_get_query_param(absolute, "uddg");
			if (target != NULL && lrs_url_is_http(target))
				return target;
			g_free(target);
		}
		return g_strdup(url);
	}

	if (g_str_has_suffix(host, "duckduckgo.com")) {
		target = lrs_url_get_query_param(url, "uddg");
		if (target != NULL && lrs_url_is_http(target))
			return target;
		g_free(target);
	}

	if (g_str_has_suffix(host, "yahoo.com") && (ru = strstr(url, "/RU=")) != NULL) {
		const gchar *end = strstr(ru + 4, "/R");
		g_autofree gchar *encoded = end != NULL ?
			g_strndup(ru + 4, (gsize)(end - (ru + 4))) : g_strdup(ru + 4);

		target = g_uri_unescape_string(encoded, NULL);
		if (target != NULL && lrs_url_is_http(target))
			return target;
		g_free(target);
	}

	if (g_str_has_suffix(host, "bing.com")) {
		g_autofree gchar *u = lrs_url_get_query_param(url, "u");

		target = decode_bing_target(u);
		if (target != NULL)
			return target;
		target = lrs_url_get_query_param(url, "url");
		if (target != NULL && lrs_url_is_http(target))
			return target;
		g_free(target);
	}

	if ((g_str_has_suffix(host, "google.com") || g_str_has_prefix(host, "google.")) &&
	    strstr(url, "/url?") != NULL) {
		target = lrs_url_get_query_param(url, "q");
		if (target == NULL)
			target = lrs_url_get_query_param(url, "url");
		if (target != NULL && lrs_url_is_http(target))
			return target;
		g_free(target);
	}

	return g_strdup(url);
}

/**
 * lrs_url_host_matches:
 * @host: (nullable): a lowercased host
 * @domain: a domain such as "example.org"
 *
 * True when @host is @domain or a subdomain of it. "notexample.org" does
 * not match "example.org".
 *
 * Returns: %TRUE on a match
 */
gboolean
lrs_url_host_matches(
	const gchar  *host,
	const gchar  *domain
){
	gsize host_len;
	gsize domain_len;

	if (host == NULL || domain == NULL || domain[0] == '\0')
		return FALSE;
	host_len = strlen(host);
	domain_len = strlen(domain);
	if (host_len == domain_len)
		return g_ascii_strcasecmp(host, domain) == 0;
	if (host_len < domain_len + 1)
		return FALSE;
	return host[host_len - domain_len - 1] == '.' &&
	       g_ascii_strcasecmp(host + host_len - domain_len, domain) == 0;
}

/**
 * lrs_url_replace_host:
 * @url: an absolute URL
 * @new_host: the replacement host, optionally with ":port"
 *
 * Used by rewrite lenses (reddit.com -> old.reddit.com).
 *
 * Returns: (transfer full): the rewritten URL, or a copy of @url if it
 *   could not be parsed
 */
gchar *
lrs_url_replace_host(
	const gchar  *url,
	const gchar  *new_host
){
	g_autoptr(GUri) uri = NULL;
	g_autofree gchar *host = NULL;
	const gchar *colon;
	gint port;

	g_return_val_if_fail(url != NULL, NULL);
	g_return_val_if_fail(new_host != NULL, g_strdup(url));

	uri = g_uri_parse(url, G_URI_FLAGS_ENCODED, NULL);
	if (uri == NULL)
		return g_strdup(url);

	colon = strchr(new_host, ':');
	if (colon != NULL) {
		host = g_strndup(new_host, (gsize)(colon - new_host));
		port = (gint)g_ascii_strtoll(colon + 1, NULL, 10);
	} else {
		host = g_strdup(new_host);
		port = -1;
	}
	return g_uri_join(G_URI_FLAGS_ENCODED, g_uri_get_scheme(uri), g_uri_get_userinfo(uri),
	                  host, port, g_uri_get_path(uri), g_uri_get_query(uri),
	                  g_uri_get_fragment(uri));
}

/**
 * lrs_url_encode_component:
 * @text: text to embed in a URL
 *
 * Percent-encodes everything outside the unreserved set, so the result is
 * safe in a path segment, a query value or a form body.
 *
 * Returns: (transfer full): the encoded text
 */
gchar *
lrs_url_encode_component(
	const gchar  *text
){
	return g_uri_escape_string(text != NULL ? text : "", NULL, FALSE);
}
