/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-proxy-pool.c - outbound proxy selection with failure accounting */

#include "lrs-error.h"
#include "net/lrs-proxy-pool.h"

#include <string.h>

typedef struct
{
	gchar  *uri;        /* normalized "scheme://[user:pass@]host:port" */
	guint   failures;
} Proxy;

struct _LrsProxyPool
{
	GObject     parent_instance;

	GPtrArray  *proxies;      /* Proxy* */
	guint       max_failures;
	gboolean    randomize;
	GMutex      lock;
};

G_DEFINE_FINAL_TYPE(LrsProxyPool, lrs_proxy_pool, G_TYPE_OBJECT)

static void
proxy_free(
	gpointer  data
){
	Proxy *proxy = data;

	g_free(proxy->uri);
	g_free(proxy);
}

static void
lrs_proxy_pool_finalize(GObject *object)
{
	LrsProxyPool *self = LRS_PROXY_POOL(object);

	g_ptr_array_unref(self->proxies);
	g_mutex_clear(&self->lock);
	G_OBJECT_CLASS(lrs_proxy_pool_parent_class)->finalize(object);
}

static void
lrs_proxy_pool_class_init(LrsProxyPoolClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = lrs_proxy_pool_finalize;
}

static void
lrs_proxy_pool_init(LrsProxyPool *self)
{
	self->proxies = g_ptr_array_new_with_free_func(proxy_free);
	g_mutex_init(&self->lock);
}

/**
 * lrs_proxy_pool_new:
 * @max_failures: failures after which a proxy is skipped
 * @randomize_credentials: give each request random SOCKS credentials
 *
 * Returns: (transfer full): an empty pool
 */
LrsProxyPool *
lrs_proxy_pool_new(
	guint     max_failures,
	gboolean  randomize_credentials
){
	LrsProxyPool *self;

	self = g_object_new(LRS_TYPE_PROXY_POOL, NULL);
	self->max_failures = MAX(max_failures, 1);
	self->randomize = randomize_credentials;
	return self;
}

/**
 * lrs_proxy_pool_normalize:
 * @proxy: "[scheme://][user:pass@]host:port"
 * @error: return location for a #GError
 *
 * Fills in the default scheme (socks5) and validates the scheme and port.
 * socks4 is upgraded to socks4a so host names are resolved by the proxy
 * and never leak through local DNS.
 *
 * Returns: (transfer full) (nullable): the normalized URI
 */
gchar *
lrs_proxy_pool_normalize(
	const gchar  *proxy,
	GError      **error
){
	g_autofree gchar *with_scheme = NULL;
	g_autoptr(GUri) uri = NULL;
	const gchar *scheme;
	g_autofree gchar *trimmed = NULL;

	if (proxy == NULL) {
		g_set_error_literal(error, LRS_ERROR, LRS_ERROR_CONFIG, "empty proxy");
		return NULL;
	}
	trimmed = g_strstrip(g_strdup(proxy));
	if (trimmed[0] == '\0') {
		g_set_error_literal(error, LRS_ERROR, LRS_ERROR_CONFIG, "empty proxy");
		return NULL;
	}
	with_scheme = strstr(trimmed, "://") != NULL ? g_strdup(trimmed)
	                                             : g_strconcat("socks5://", trimmed, NULL);
	uri = g_uri_parse(with_scheme, G_URI_FLAGS_ENCODED, NULL);
	if (uri == NULL || g_uri_get_host(uri) == NULL || g_uri_get_port(uri) <= 0) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
		            "invalid proxy '%s' (expected scheme://host:port)", trimmed);
		return NULL;
	}
	scheme = g_uri_get_scheme(uri);
	if (g_ascii_strcasecmp(scheme, "socks4") == 0) {
		return g_uri_join(G_URI_FLAGS_ENCODED, "socks4a", g_uri_get_userinfo(uri),
		                  g_uri_get_host(uri), g_uri_get_port(uri), "", NULL, NULL);
	}
	if (g_ascii_strcasecmp(scheme, "socks5") != 0 && g_ascii_strcasecmp(scheme, "socks4a") != 0 &&
	    g_ascii_strcasecmp(scheme, "http") != 0 && g_ascii_strcasecmp(scheme, "https") != 0 &&
	    g_ascii_strcasecmp(scheme, "socks") != 0) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
		            "unsupported proxy scheme '%s' (http, https, socks4, socks4a, socks5)", scheme);
		return NULL;
	}
	return g_uri_join(G_URI_FLAGS_ENCODED, scheme, g_uri_get_userinfo(uri),
	                  g_uri_get_host(uri), g_uri_get_port(uri), "", NULL, NULL);
}

/**
 * lrs_proxy_pool_add:
 * @self: a #LrsProxyPool
 * @proxy: a proxy specification
 * @error: return location for a #GError
 *
 * Returns: %TRUE if the proxy was valid and added
 */
gboolean
lrs_proxy_pool_add(
	LrsProxyPool  *self,
	const gchar   *proxy,
	GError       **error
){
	Proxy *entry;
	gchar *normalized;

	g_return_val_if_fail(LRS_IS_PROXY_POOL(self), FALSE);

	normalized = lrs_proxy_pool_normalize(proxy, error);
	if (normalized == NULL)
		return FALSE;
	entry = g_new0(Proxy, 1);
	entry->uri = normalized;
	g_mutex_lock(&self->lock);
	g_ptr_array_add(self->proxies, entry);
	g_mutex_unlock(&self->lock);
	return TRUE;
}

/**
 * lrs_proxy_pool_load_file:
 * @self: a #LrsProxyPool
 * @path: a file with one proxy per line; "#" starts a comment
 * @error: return location for a #GError
 *
 * Returns: %TRUE if every non-comment line was a valid proxy
 */
gboolean
lrs_proxy_pool_load_file(
	LrsProxyPool  *self,
	const gchar   *path,
	GError       **error
){
	g_autofree gchar *contents = NULL;
	g_auto(GStrv) lines = NULL;
	g_autoptr(GError) local = NULL;
	guint i;

	g_return_val_if_fail(LRS_IS_PROXY_POOL(self), FALSE);

	if (!g_file_get_contents(path, &contents, NULL, &local)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "cannot read proxy list %s: %s",
		            path, local->message);
		return FALSE;
	}
	lines = g_strsplit(contents, "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		gchar *hash = strchr(lines[i], '#');
		gchar *line;

		if (hash != NULL)
			*hash = '\0';
		line = g_strstrip(lines[i]);
		if (line[0] == '\0')
			continue;
		if (!lrs_proxy_pool_add(self, line, &local)) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "%s:%u: %s",
			            path, i + 1, local->message);
			return FALSE;
		}
	}
	return TRUE;
}

/**
 * lrs_proxy_pool_get_size:
 * @self: a #LrsProxyPool
 *
 * Returns: the number of configured proxies
 */
guint
lrs_proxy_pool_get_size(
	LrsProxyPool  *self
){
	g_return_val_if_fail(LRS_IS_PROXY_POOL(self), 0);
	return self->proxies->len;
}

static gchar *
random_token(void)
{
	static const gchar alphabet[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
	gchar buf[25];
	guint i;

	for (i = 0; i < sizeof buf - 1; i++)
		buf[i] = alphabet[g_random_int_range(0, (gint32)(sizeof alphabet - 1))];
	buf[sizeof buf - 1] = '\0';
	return g_strdup(buf);
}

/* Replaces any credentials with fresh random ones (Tor IsolateSOCKSAuth). */
static gchar *
with_random_credentials(
	const gchar  *uri_text
){
	g_autoptr(GUri) uri = g_uri_parse(uri_text, G_URI_FLAGS_ENCODED, NULL);
	g_autofree gchar *user = random_token();
	g_autofree gchar *pass = random_token();
	g_autofree gchar *userinfo = g_strconcat(user, ":", pass, NULL);

	if (uri == NULL)
		return g_strdup(uri_text);
	return g_uri_join(G_URI_FLAGS_ENCODED, g_uri_get_scheme(uri), userinfo,
	                  g_uri_get_host(uri), g_uri_get_port(uri), "", NULL, NULL);
}

/* Strips credentials so a proxy compares equal to the one it came from. */
static gchar *
without_credentials(
	const gchar  *uri_text
){
	g_autoptr(GUri) uri = g_uri_parse(uri_text, G_URI_FLAGS_ENCODED, NULL);

	if (uri == NULL)
		return g_strdup(uri_text);
	return g_uri_join(G_URI_FLAGS_ENCODED, g_uri_get_scheme(uri), NULL,
	                  g_uri_get_host(uri), g_uri_get_port(uri), "", NULL, NULL);
}

static Proxy *
find_locked(
	LrsProxyPool  *self,
	const gchar   *proxy
){
	g_autofree gchar *bare = NULL;
	guint i;

	if (proxy == NULL)
		return NULL;
	bare = without_credentials(proxy);
	for (i = 0; i < self->proxies->len; i++) {
		Proxy *entry = g_ptr_array_index(self->proxies, i);
		g_autofree gchar *entry_bare = without_credentials(entry->uri);

		if (g_strcmp0(entry->uri, proxy) == 0 || g_strcmp0(entry_bare, bare) == 0)
			return entry;
	}
	return NULL;
}

/**
 * lrs_proxy_pool_pick:
 * @self: a #LrsProxyPool
 * @avoid: (nullable): a proxy to avoid (the one that just failed)
 *
 * Picks a random healthy proxy. When every proxy has reached the failure
 * limit the counts are reset (all failing at once usually means our own
 * network blipped). @avoid is skipped when an alternative exists.
 *
 * Returns: (transfer full) (nullable): a proxy URI, %NULL for an empty pool
 */
gchar *
lrs_proxy_pool_pick(
	LrsProxyPool  *self,
	const gchar   *avoid
){
	g_autoptr(GPtrArray) healthy = NULL;
	Proxy *avoided;
	Proxy *chosen;
	guint i;

	g_return_val_if_fail(LRS_IS_PROXY_POOL(self), NULL);

	g_mutex_lock(&self->lock);
	if (self->proxies->len == 0) {
		g_mutex_unlock(&self->lock);
		return NULL;
	}
	avoided = find_locked(self, avoid);
	healthy = g_ptr_array_new();
	for (i = 0; i < self->proxies->len; i++) {
		Proxy *entry = g_ptr_array_index(self->proxies, i);

		if (entry->failures < self->max_failures && entry != avoided)
			g_ptr_array_add(healthy, entry);
	}
	if (healthy->len == 0 && avoided != NULL && avoided->failures < self->max_failures)
		g_ptr_array_add(healthy, avoided);
	if (healthy->len == 0) {
		for (i = 0; i < self->proxies->len; i++) {
			Proxy *entry = g_ptr_array_index(self->proxies, i);

			entry->failures = 0;
			if (entry != avoided || self->proxies->len == 1)
				g_ptr_array_add(healthy, entry);
		}
	}
	chosen = g_ptr_array_index(healthy, (guint)g_random_int_range(0, (gint32)healthy->len));
	g_mutex_unlock(&self->lock);

	return self->randomize ? with_random_credentials(chosen->uri) : g_strdup(chosen->uri);
}

/**
 * lrs_proxy_pool_record_failure:
 * @self: a #LrsProxyPool
 * @proxy: a URI returned by lrs_proxy_pool_pick()
 *
 * Counts a transport failure against @proxy.
 */
void
lrs_proxy_pool_record_failure(
	LrsProxyPool  *self,
	const gchar   *proxy
){
	Proxy *entry;

	g_return_if_fail(LRS_IS_PROXY_POOL(self));
	g_mutex_lock(&self->lock);
	entry = find_locked(self, proxy);
	if (entry != NULL)
		entry->failures++;
	g_mutex_unlock(&self->lock);
}

/**
 * lrs_proxy_pool_record_success:
 * @self: a #LrsProxyPool
 * @proxy: a URI returned by lrs_proxy_pool_pick()
 *
 * Resets @proxy's failure count.
 */
void
lrs_proxy_pool_record_success(
	LrsProxyPool  *self,
	const gchar   *proxy
){
	Proxy *entry;

	g_return_if_fail(LRS_IS_PROXY_POOL(self));
	g_mutex_lock(&self->lock);
	entry = find_locked(self, proxy);
	if (entry != NULL)
		entry->failures = 0;
	g_mutex_unlock(&self->lock);
}

/**
 * lrs_proxy_pool_get_failures:
 * @self: a #LrsProxyPool
 * @proxy: a proxy URI
 *
 * Returns: the current failure count, 0 for unknown proxies
 */
guint
lrs_proxy_pool_get_failures(
	LrsProxyPool  *self,
	const gchar   *proxy
){
	Proxy *entry;
	guint failures;

	g_return_val_if_fail(LRS_IS_PROXY_POOL(self), 0);
	g_mutex_lock(&self->lock);
	entry = find_locked(self, proxy);
	failures = entry != NULL ? entry->failures : 0;
	g_mutex_unlock(&self->lock);
	return failures;
}

/**
 * lrs_proxy_pool_get_randomize:
 * @self: a #LrsProxyPool
 *
 * Returns: %TRUE if each pick carries fresh random credentials
 */
gboolean
lrs_proxy_pool_get_randomize(
	LrsProxyPool  *self
){
	g_return_val_if_fail(LRS_IS_PROXY_POOL(self), FALSE);
	return self->randomize;
}
