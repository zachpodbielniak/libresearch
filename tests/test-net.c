/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* test-net.c - IP classification, proxies, the HTTP client and the SSRF guard */

#include "support/lrs-test-support.h"

#include <string.h>

/* ------------------------------------------------------------------------ */
/* IP classification                                                        */
/* ------------------------------------------------------------------------ */

static void
test_ip_public(void)
{
	static const struct { const gchar *ip; gboolean is_public; } cases[] = {
		{ "8.8.8.8", TRUE }, { "1.1.1.1", TRUE }, { "93.184.216.34", TRUE },
		{ "127.0.0.1", FALSE }, { "127.255.0.9", FALSE }, { "10.1.2.3", FALSE },
		{ "172.16.0.1", FALSE }, { "172.31.255.255", FALSE }, { "172.32.0.1", TRUE },
		{ "192.168.1.1", FALSE }, { "169.254.169.254", FALSE }, { "100.64.0.1", FALSE },
		{ "0.0.0.0", FALSE }, { "224.0.0.1", FALSE }, { "255.255.255.255", FALSE },
		{ "198.18.0.1", FALSE }, { "192.0.2.10", FALSE },
		{ "2606:4700:4700::1111", TRUE }, { "::1", FALSE }, { "::", FALSE },
		{ "fe80::1", FALSE }, { "fc00::1", FALSE }, { "fd12:3456::1", FALSE },
		{ "ff02::1", FALSE }, { "2001:db8::1", FALSE },
		/* IPv6 spellings of private IPv4 targets */
		{ "::ffff:127.0.0.1", FALSE }, { "::ffff:10.0.0.1", FALSE }, { "::ffff:8.8.8.8", TRUE },
		{ "64:ff9b::7f00:1", FALSE }, { "64:ff9b::808:808", TRUE }, { "::127.0.0.1", FALSE },
		{ "not-an-ip", FALSE },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		if (lrs_ip_string_is_public(cases[i].ip) != cases[i].is_public)
			g_error("%s: expected %s", cases[i].ip, cases[i].is_public ? "public" : "non-public");
	}
}

static void
test_host_local(void)
{
	static const struct { const gchar *host; gboolean local; } cases[] = {
		{ "127.0.0.1", TRUE }, { "10.0.0.5", TRUE }, { "[::1]", TRUE }, { "::1", TRUE },
		{ "8.8.8.8", FALSE }, { "[2606:4700:4700::1111]", FALSE },
		{ "localhost", TRUE }, { "LOCALHOST", TRUE }, { "app.localhost", TRUE },
		{ "searx", TRUE }, { "nas.lan", TRUE }, { "printer.local", TRUE },
		{ "db.internal", TRUE }, { "box.home.arpa", TRUE }, { "host.localdomain", TRUE },
		{ "localhost.", TRUE },
		{ "example.com", FALSE }, { "www.bing.com", FALSE }, { "local.example.com", FALSE },
		{ "", FALSE }, { NULL, FALSE },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		if (lrs_host_is_local(cases[i].host) != cases[i].local)
			g_error("%s: expected %s", cases[i].host != NULL ? cases[i].host : "(null)",
			        cases[i].local ? "local" : "not local");
	}
}

static void
test_client_resolution(void)
{
	const gchar *trusted[] = { "127.0.0.1/32", "10.0.0.0/8", NULL };
	g_autofree gchar *direct = lrs_ip_resolve_client("203.0.113.9", "1.2.3.4", trusted);
	g_autofree gchar *proxied = lrs_ip_resolve_client("127.0.0.1", "198.51.100.7", trusted);
	g_autofree gchar *chain = lrs_ip_resolve_client("127.0.0.1", "6.6.6.6, 198.51.100.7, 10.0.0.5", trusted);
	g_autofree gchar *garbage = lrs_ip_resolve_client("127.0.0.1", "not-an-ip", trusted);
	g_autofree gchar *mapped = lrs_ip_resolve_client("::ffff:127.0.0.1", "198.51.100.8", trusted);

	/* an untrusted peer cannot choose its own key */
	g_assert_cmpstr(direct, ==, "203.0.113.9");
	g_assert_cmpstr(proxied, ==, "198.51.100.7");
	/* walk from the right, skipping trusted hops; spoofed left entries are ignored */
	g_assert_cmpstr(chain, ==, "198.51.100.7");
	g_assert_cmpstr(garbage, ==, "127.0.0.1");
	g_assert_cmpstr(mapped, ==, "198.51.100.8");
}

/* ------------------------------------------------------------------------ */
/* Proxy pool                                                               */
/* ------------------------------------------------------------------------ */

static void
test_proxy_pool(void)
{
	g_autoptr(LrsProxyPool) pool = lrs_proxy_pool_new(2, FALSE);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *normalized = lrs_proxy_pool_normalize("127.0.0.1:9050", NULL);
	g_autofree gchar *socks4 = lrs_proxy_pool_normalize("socks4://proxy.example:1080", NULL);
	g_autofree gchar *list = g_build_filename(g_get_user_cache_dir(), "proxies.txt", NULL);
	gchar *picked;
	guint i;

	g_assert_cmpstr(normalized, ==, "socks5://127.0.0.1:9050");
	g_assert_cmpstr(socks4, ==, "socks4a://proxy.example:1080");
	g_assert_null(lrs_proxy_pool_normalize("ftp://x:1", &error));
	g_clear_error(&error);
	g_assert_null(lrs_proxy_pool_normalize("no-port.example", &error));
	g_clear_error(&error);
	g_assert_null(lrs_proxy_pool_pick(pool, NULL));

	g_mkdir_with_parents(g_get_user_cache_dir(), 0700);
	g_assert_true(g_file_set_contents(list, "# comment\nsocks5://a.example:1\n\nhttp://b.example:2 # trailing\n", -1, NULL));
	g_assert_true(lrs_proxy_pool_load_file(pool, list, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(lrs_proxy_pool_get_size(pool), ==, 2);

	/* avoid: the other proxy is chosen when possible */
	for (i = 0; i < 20; i++) {
		picked = lrs_proxy_pool_pick(pool, "socks5://a.example:1");
		g_assert_cmpstr(picked, ==, "http://b.example:2");
		g_free(picked);
	}
	/* failures take a proxy out of rotation... */
	lrs_proxy_pool_record_failure(pool, "http://b.example:2");
	lrs_proxy_pool_record_failure(pool, "http://b.example:2");
	g_assert_cmpuint(lrs_proxy_pool_get_failures(pool, "http://b.example:2"), ==, 2);
	for (i = 0; i < 20; i++) {
		picked = lrs_proxy_pool_pick(pool, NULL);
		g_assert_cmpstr(picked, ==, "socks5://a.example:1");
		g_free(picked);
	}
	/* ...success restores it, and when all have failed the counts reset */
	lrs_proxy_pool_record_success(pool, "http://b.example:2");
	g_assert_cmpuint(lrs_proxy_pool_get_failures(pool, "http://b.example:2"), ==, 0);
	lrs_proxy_pool_record_failure(pool, "socks5://a.example:1");
	lrs_proxy_pool_record_failure(pool, "socks5://a.example:1");
	lrs_proxy_pool_record_failure(pool, "http://b.example:2");
	lrs_proxy_pool_record_failure(pool, "http://b.example:2");
	picked = lrs_proxy_pool_pick(pool, NULL);
	g_assert_nonnull(picked);
	g_free(picked);
	g_assert_cmpuint(lrs_proxy_pool_get_failures(pool, "socks5://a.example:1"), ==, 0);

	g_assert_true(g_file_set_contents(list, "socks5://ok.example:1\nbad line here\n", -1, NULL));
	g_assert_false(lrs_proxy_pool_load_file(pool, list, &error));
	g_assert_nonnull(strstr(error->message, ":2:"));
}

static void
test_proxy_randomized(void)
{
	g_autoptr(LrsProxyPool) pool = lrs_proxy_pool_new(3, TRUE);
	g_autofree gchar *a = NULL;
	g_autofree gchar *b = NULL;

	g_assert_true(lrs_proxy_pool_add(pool, "socks5://127.0.0.1:9050", NULL));
	a = lrs_proxy_pool_pick(pool, NULL);
	b = lrs_proxy_pool_pick(pool, NULL);
	g_assert_true(g_str_has_prefix(a, "socks5://"));
	g_assert_nonnull(strchr(a, '@'));
	g_assert_cmpstr(a, !=, b);
	/* failure accounting still finds the proxy behind fresh credentials */
	lrs_proxy_pool_record_failure(pool, a);
	g_assert_cmpuint(lrs_proxy_pool_get_failures(pool, b), ==, 1);
}

/* ------------------------------------------------------------------------ */
/* HTTP client                                                              */
/* ------------------------------------------------------------------------ */

static GBytes *
send_sync(
	LrsHttpClient         *client,
	SoupMessage           *message,
	const LrsHttpOptions  *options,
	GCancellable          *cancellable,
	GError               **error
){
	GAsyncResult *result = NULL;
	GBytes *body;

	lrs_http_client_send_async(client, message, options, cancellable, lrs_test_store_result, &result);
	lrs_test_wait(&result);
	body = lrs_http_client_send_finish(client, result, error);
	g_object_unref(result);
	return body;
}

static void
test_http_basics(void)
{
	g_autoptr(LrsTestServer) server = lrs_test_server_new();
	g_autoptr(LrsHttpClient) client = lrs_http_client_new(NULL, NULL);
	g_autofree gchar *url = NULL;
	g_autoptr(SoupMessage) message = NULL;
	g_autoptr(GBytes) body = NULL;
	g_autoptr(GError) error = NULL;
	LrsHttpOptions options;

	lrs_test_server_add(server, "/ok", 200, "text/plain", "hello");
	lrs_test_server_add(server, "/teapot", 418, "text/plain", "short and stout");
	url = lrs_test_server_url(server, "/ok");
	lrs_http_client_options_init(&options);
	options.use_proxy = FALSE;

	message = soup_message_new("GET", url);
	body = send_sync(client, message, &options, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpmem(g_bytes_get_data(body, NULL), g_bytes_get_size(body), "hello", 5);
	g_assert_nonnull(soup_message_headers_get_one(soup_message_get_request_headers(message), "User-Agent"));
	g_assert_cmpstr(soup_message_headers_get_one(soup_message_get_request_headers(message), "Accept-Language"),
	                ==, "en-US,en;q=0.5");

	/* any status is a successful transfer; the caller classifies it */
	g_clear_object(&message);
	g_clear_pointer(&body, g_bytes_unref);
	g_free(url);
	url = lrs_test_server_url(server, "/teapot");
	message = soup_message_new("GET", url);
	body = send_sync(client, message, &options, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(soup_message_get_status(message), ==, 418);
}

static void
test_http_limits(void)
{
	g_autoptr(LrsTestServer) server = lrs_test_server_new();
	g_autoptr(LrsHttpClient) client = lrs_http_client_new(NULL, NULL);
	g_autofree gchar *big = g_strnfill(100000, 'x');
	g_autofree gchar *big_url = NULL;
	g_autofree gchar *slow_url = NULL;
	g_autoptr(SoupMessage) message = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GCancellable) cancellable = g_cancellable_new();
	GBytes *body;
	LrsHttpOptions options;
	gint64 started;

	lrs_test_server_add(server, "/big", 200, "text/plain", big);
	lrs_test_server_add(server, "/slow", 200, "text/plain", "late");
	lrs_test_server_set_delay(server, "/slow", 2000);
	big_url = lrs_test_server_url(server, "/big");
	slow_url = lrs_test_server_url(server, "/slow");
	lrs_http_client_options_init(&options);
	options.use_proxy = FALSE;

	/* size limit */
	options.max_bytes = 1000;
	message = soup_message_new("GET", big_url);
	body = send_sync(client, message, &options, NULL, &error);
	g_assert_null(body);
	g_assert_error(error, LRS_ERROR, LRS_ERROR_TOO_LARGE);
	g_clear_error(&error);
	g_clear_object(&message);

	/* deadline */
	options.max_bytes = 0;
	options.timeout_ms = 200;
	started = g_get_monotonic_time();
	message = soup_message_new("GET", slow_url);
	body = send_sync(client, message, &options, NULL, &error);
	g_assert_null(body);
	g_assert_error(error, LRS_ERROR, LRS_ERROR_TIMEOUT);
	g_assert_cmpint(g_get_monotonic_time() - started, <, 1500 * 1000);
	g_clear_error(&error);
	g_clear_object(&message);

	/* caller cancellation is reported as cancellation, not a timeout */
	options.timeout_ms = 0;
	message = soup_message_new("GET", slow_url);
	g_cancellable_cancel(cancellable);
	body = send_sync(client, message, &options, cancellable, &error);
	g_assert_null(body);
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
}

/* Counts completions of a send, keeping the first result. */
typedef struct
{
	guint          calls;
	GAsyncResult  *result;
	gint64         at;
} Counted;

static void
count_result(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	Counted *c = user_data;

	(void)source;
	if (c->calls++ == 0) {
		c->result = g_object_ref(result);
		c->at = g_get_monotonic_time();
	}
}

/* Iterates the default context for @ms milliseconds. */
static void
iterate_for(
	guint  ms
){
	gint64 until = g_get_monotonic_time() + (gint64)ms * 1000;

	while (g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
}

/*
 * The deadline and a caller's cancellation answer at once and exactly
 * once, however late the transport reports back: the server here
 * answers well after both, and the callback must not run again then.
 */
static void
test_http_answers_once(void)
{
	g_autoptr(LrsTestServer) server = lrs_test_server_new();
	g_autoptr(LrsHttpClient) client = lrs_http_client_new(NULL, NULL);
	g_autofree gchar *url = NULL;
	g_autoptr(GError) error = NULL;
	LrsHttpOptions options;
	guint round;

	lrs_test_server_add(server, "/late", 200, "text/plain", "late");
	lrs_test_server_set_delay(server, "/late", 400);
	url = lrs_test_server_url(server, "/late");
	lrs_http_client_options_init(&options);
	options.use_proxy = FALSE;

	for (round = 0; round < 2; round++) {
		g_autoptr(SoupMessage) message = soup_message_new("GET", url);
		g_autoptr(GCancellable) cancellable = g_cancellable_new();
		Counted counted = { 0, NULL, 0 };
		gint64 started = g_get_monotonic_time();
		GBytes *body;

		/* round 0: a 60 ms deadline; round 1: the caller cancels at 60 ms */
		options.timeout_ms = round == 0 ? 60 : 0;
		lrs_http_client_send_async(client, message, &options, cancellable, count_result, &counted);
		if (round == 1) {
			iterate_for(60);
			g_cancellable_cancel(cancellable);
		}
		while (counted.calls == 0) {
			g_assert_cmpint(g_get_monotonic_time() - started, <, 2 * G_USEC_PER_SEC);
			g_main_context_iteration(NULL, TRUE);
		}
		g_assert_cmpint(counted.at - started, <, 300 * 1000);
		body = lrs_http_client_send_finish(client, counted.result, &error);
		g_assert_null(body);
		if (round == 0)
			g_assert_error(error, LRS_ERROR, LRS_ERROR_TIMEOUT);
		else
			g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
		g_clear_error(&error);
		g_object_unref(counted.result);
		/* the server's late answer arrives: still one call */
		iterate_for(600);
		g_assert_cmpuint(counted.calls, ==, 1);
	}
}

static void
test_http_guard_and_proxy_failure(void)
{
	g_autoptr(LrsTestServer) server = lrs_test_server_new();
	g_autoptr(LrsProxyPool) pool = lrs_proxy_pool_new(5, FALSE);
	g_autoptr(LrsHttpClient) guarded = lrs_http_client_new(NULL, NULL);
	g_autoptr(LrsHttpClient) proxied = NULL;
	g_autofree gchar *url = NULL;
	g_autoptr(SoupMessage) message = NULL;
	g_autoptr(GError) error = NULL;
	GBytes *body;
	LrsHttpOptions options;

	lrs_test_server_add(server, "/x", 200, "text/plain", "x");
	url = lrs_test_server_url(server, "/x");

	/* the peer check refuses loopback even though the URL looked fine */
	lrs_http_client_options_init(&options);
	options.use_proxy = FALSE;
	options.guard_private = TRUE;
	message = soup_message_new("GET", url);
	body = send_sync(guarded, message, &options, NULL, &error);
	g_assert_null(body);
	g_assert_error(error, LRS_ERROR, LRS_ERROR_FORBIDDEN);
	g_clear_error(&error);
	g_clear_object(&message);
	g_assert_cmpuint(lrs_test_server_hits(server, "/x"), ==, 0);

	/* a dead proxy: the transport error is counted against it and retried */
	g_assert_true(lrs_proxy_pool_add(pool, "http://127.0.0.1:1", NULL));
	proxied = lrs_http_client_new(pool, NULL);
	lrs_http_client_options_init(&options);
	options.max_retries = 2;
	options.timeout_ms = 3000;
	message = soup_message_new("GET", url);
	body = send_sync(proxied, message, &options, NULL, &error);
	g_assert_null(body);
	g_assert_error(error, LRS_ERROR, LRS_ERROR_NETWORK);
	g_assert_cmpuint(lrs_proxy_pool_get_failures(pool, "http://127.0.0.1:1"), ==, 3);
}

/* ------------------------------------------------------------------------ */
/* A resolver that sends made-up public-looking names to 127.0.0.1           */
/* ------------------------------------------------------------------------ */

/*
 * The redirect guard only acts when a request starts at a host that is not
 * local by its spelling. Test servers listen on 127.0.0.1, so this resolver
 * answers *.example with 127.0.0.1 to stand in for a public engine.
 */
typedef struct { GResolver parent_instance; } FakeResolver;
typedef struct { GResolverClass parent_class; } FakeResolverClass;

static GType fake_resolver_get_type(void);
G_DEFINE_TYPE(FakeResolver, fake_resolver, G_TYPE_RESOLVER)

static GList *
fake_lookup(
	const gchar               *hostname,
	GResolverNameLookupFlags   flags,
	GError                   **error
){
	if (!g_str_has_suffix(hostname, ".example") || (flags & G_RESOLVER_NAME_LOOKUP_FLAGS_IPV6_ONLY) != 0) {
		g_set_error(error, G_RESOLVER_ERROR, G_RESOLVER_ERROR_NOT_FOUND, "no address for %s", hostname);
		return NULL;
	}
	return g_list_prepend(NULL, g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4));
}

static GList *
fake_lookup_by_name(
	GResolver     *resolver,
	const gchar   *hostname,
	GCancellable  *cancellable,
	GError       **error
){
	(void)resolver;
	(void)cancellable;
	return fake_lookup(hostname, G_RESOLVER_NAME_LOOKUP_FLAGS_DEFAULT, error);
}

static GList *
fake_lookup_by_name_with_flags(
	GResolver                 *resolver,
	const gchar               *hostname,
	GResolverNameLookupFlags   flags,
	GCancellable              *cancellable,
	GError                   **error
){
	(void)resolver;
	(void)cancellable;
	return fake_lookup(hostname, flags, error);
}

static void
fake_lookup_by_name_with_flags_async(
	GResolver                 *resolver,
	const gchar               *hostname,
	GResolverNameLookupFlags   flags,
	GCancellable              *cancellable,
	GAsyncReadyCallback        callback,
	gpointer                   user_data
){
	g_autoptr(GTask) task = g_task_new(resolver, cancellable, callback, user_data);
	GError *error = NULL;
	GList *addresses = fake_lookup(hostname, flags, &error);

	if (addresses == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, addresses, (GDestroyNotify)g_resolver_free_addresses);
}

static void
fake_lookup_by_name_async(
	GResolver            *resolver,
	const gchar          *hostname,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	fake_lookup_by_name_with_flags_async(resolver, hostname, G_RESOLVER_NAME_LOOKUP_FLAGS_DEFAULT,
	                                     cancellable, callback, user_data);
}

static GList *
fake_lookup_finish(
	GResolver     *resolver,
	GAsyncResult  *result,
	GError       **error
){
	(void)resolver;
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
fake_resolver_class_init(
	FakeResolverClass  *klass
){
	GResolverClass *resolver_class = G_RESOLVER_CLASS(klass);

	resolver_class->lookup_by_name = fake_lookup_by_name;
	resolver_class->lookup_by_name_async = fake_lookup_by_name_async;
	resolver_class->lookup_by_name_finish = fake_lookup_finish;
	resolver_class->lookup_by_name_with_flags = fake_lookup_by_name_with_flags;
	resolver_class->lookup_by_name_with_flags_async = fake_lookup_by_name_with_flags_async;
	resolver_class->lookup_by_name_with_flags_finish = fake_lookup_finish;
}

static void
fake_resolver_init(
	FakeResolver  *self
){
	(void)self;
}

/* Sends @path on @base's port under @host; returns the body or sets @error. */
static GBytes *
send_to_host(
	LrsHttpClient         *client,
	LrsTestServer         *server,
	const gchar           *host,
	const gchar           *path,
	const LrsHttpOptions  *options,
	GError               **error
){
	g_autoptr(GUri) base = g_uri_parse(lrs_test_server_base(server), G_URI_FLAGS_NONE, NULL);
	g_autofree gchar *url = g_strdup_printf("http://%s:%d%s", host, g_uri_get_port(base), path);
	g_autoptr(SoupMessage) message = soup_message_new("GET", url);

	return send_sync(client, message, options, NULL, error);
}

static void
test_http_redirect_guard(void)
{
	g_autoptr(LrsTestServer) server = lrs_test_server_new();
	g_autoptr(LrsHttpClient) client = lrs_http_client_new(NULL, NULL);
	g_autoptr(GResolver) previous = g_resolver_get_default();
	g_autoptr(GResolver) fake = g_object_new(fake_resolver_get_type(), NULL);
	g_autoptr(GUri) base = g_uri_parse(lrs_test_server_base(server), G_URI_FLAGS_NONE, NULL);
	g_autofree gchar *to_literal = NULL;
	g_autofree gchar *to_other = NULL;
	g_autofree gchar *to_same = NULL;
	g_autoptr(GError) error = NULL;
	GBytes *body;
	LrsHttpOptions options;

	g_resolver_set_default(fake);
	to_literal = g_strdup_printf("http://127.0.0.1:%d/secret", g_uri_get_port(base));
	to_other = g_strdup_printf("http://other.example:%d/secret", g_uri_get_port(base));
	to_same = g_strdup_printf("http://engine.example:%d/ok", g_uri_get_port(base));
	lrs_test_server_add(server, "/ok", 200, "text/plain", "ok");
	lrs_test_server_add(server, "/secret", 200, "text/plain", "internal");
	lrs_test_server_add_redirect(server, "/to-literal", to_literal);
	lrs_test_server_add_redirect(server, "/to-other", to_other);
	lrs_test_server_add_redirect(server, "/to-same", to_same);
	lrs_http_client_options_init(&options);
	options.use_proxy = FALSE;
	options.max_retries = 0;
	g_assert_true(options.guard_redirects);

	/* a host that resolves privately is fine when asked for directly */
	body = send_to_host(client, server, "engine.example", "/ok", &options, &error);
	g_assert_no_error(error);
	g_bytes_unref(body);

	/* ... and so is a redirect that stays on that host */
	body = send_to_host(client, server, "engine.example", "/to-same", &options, &error);
	g_assert_no_error(error);
	g_bytes_unref(body);

	/* a redirect to a private address literal is refused by its spelling */
	body = send_to_host(client, server, "engine.example", "/to-literal", &options, &error);
	g_assert_null(body);
	g_assert_error(error, LRS_ERROR, LRS_ERROR_FORBIDDEN);
	g_assert_nonnull(strstr(error->message, "redirect"));
	g_clear_error(&error);

	/* a redirect to another name that resolves privately is refused at connect */
	body = send_to_host(client, server, "engine.example", "/to-other", &options, &error);
	g_assert_null(body);
	g_assert_error(error, LRS_ERROR, LRS_ERROR_FORBIDDEN);
	g_clear_error(&error);
	g_assert_cmpuint(lrs_test_server_hits(server, "/secret"), ==, 0);

	/* a request aimed at a local host may redirect within the local network */
	body = send_to_host(client, server, "127.0.0.1", "/to-other", &options, &error);
	g_assert_no_error(error);
	g_bytes_unref(body);
	g_assert_cmpuint(lrs_test_server_hits(server, "/secret"), ==, 1);

	/* and the guard can be switched off */
	options.guard_redirects = FALSE;
	body = send_to_host(client, server, "engine.example", "/to-literal", &options, &error);
	g_assert_no_error(error);
	g_bytes_unref(body);
	g_assert_cmpuint(lrs_test_server_hits(server, "/secret"), ==, 2);

	g_resolver_set_default(previous);
}

/* ------------------------------------------------------------------------ */
/* SSRF guard                                                               */
/* ------------------------------------------------------------------------ */

static GBytes *
safe_fetch(
	LrsHttpClient              *client,
	const gchar                *url,
	const LrsSafeFetchOptions  *options,
	gchar                     **out_type,
	gchar                     **out_final,
	GError                    **error
){
	GAsyncResult *result = NULL;
	GBytes *body;

	lrs_safe_fetch_async(client, url, options, NULL, lrs_test_store_result, &result);
	lrs_test_wait(&result);
	body = lrs_safe_fetch_finish(result, out_type, out_final, error);
	g_object_unref(result);
	return body;
}

static void
test_safe_fetch_policy(void)
{
	static const gchar * const refused[] = {
		"file:///etc/passwd", "gopher://x/", "javascript:alert(1)",
		"http://user:pass@example.org/", "https://", "not a url",
	};
	g_autoptr(LrsHttpClient) client = lrs_http_client_new(NULL, NULL);
	g_autoptr(LrsTestServer) server = lrs_test_server_new();
	g_autofree gchar *port_url = lrs_test_server_url(server, "/img");
	static const gchar * const blocked_hosts[] = {
		"http://127.0.0.1:", "http://localhost:", "http://[::1]:",
		"http://[::ffff:127.0.0.1]:", "http://2130706433:", "http://0x7f.1:",
		"http://printer.local:",
	};
	LrsSafeFetchOptions options;
	const gchar *port;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(refused); i++) {
		g_autoptr(GError) error = NULL;

		g_assert_false(lrs_safe_fetch_check_url(refused[i], &error));
		g_assert_nonnull(error);
	}

	lrs_test_server_add(server, "/img", 200, "image/png", "PNG");
	port = strrchr(port_url, ':') + 1;
	memset(&options, 0, sizeof options);
	options.max_bytes = 1024;
	options.timeout_ms = 3000;
	options.max_redirects = 3;
	for (i = 0; i < G_N_ELEMENTS(blocked_hosts); i++) {
		g_autoptr(GError) error = NULL;
		g_autofree gchar *port_only = g_strndup(port, strcspn(port, "/"));
		g_autofree gchar *url = g_strconcat(blocked_hosts[i], port_only, "/img", NULL);
		GBytes *body = safe_fetch(client, url, &options, NULL, NULL, &error);

		g_assert_null(body);
		if (!g_error_matches(error, LRS_ERROR, LRS_ERROR_FORBIDDEN) &&
		    !g_error_matches(error, LRS_ERROR, LRS_ERROR_NETWORK))
			g_error("%s: unexpected error %s", url, error->message);
	}
	g_assert_cmpuint(lrs_test_server_hits(server, "/img"), ==, 0);
}

static void
test_safe_fetch_allowed_private(void)
{
	g_autoptr(LrsHttpClient) client = lrs_http_client_new(NULL, NULL);
	g_autoptr(LrsTestServer) server = lrs_test_server_new();
	g_autofree gchar *img = NULL;
	g_autofree gchar *hop = NULL;
	g_autofree gchar *html = NULL;
	g_autofree gchar *loop = NULL;
	g_autofree gchar *to_file = NULL;
	g_autofree gchar *type = NULL;
	g_autofree gchar *final_url = NULL;
	g_autoptr(GError) error = NULL;
	LrsSafeFetchOptions options;
	GBytes *body;

	lrs_test_server_add(server, "/img", 200, "image/png", "PNGDATA");
	lrs_test_server_add(server, "/page", 200, "text/html", "<p>no</p>");
	img = lrs_test_server_url(server, "/img");
	lrs_test_server_add_redirect(server, "/hop", img);
	lrs_test_server_add_redirect(server, "/loop", "/loop");
	lrs_test_server_add_redirect(server, "/to-file", "file:///etc/passwd");
	hop = lrs_test_server_url(server, "/hop");
	html = lrs_test_server_url(server, "/page");
	loop = lrs_test_server_url(server, "/loop");
	to_file = lrs_test_server_url(server, "/to-file");

	memset(&options, 0, sizeof options);
	options.max_bytes = 1024;
	options.timeout_ms = 3000;
	options.max_redirects = 3;
	options.allow_private = TRUE;
	options.require_type_prefix = "image/";

	/* redirects are followed hop by hop */
	body = safe_fetch(client, hop, &options, &type, &final_url, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(type, ==, "image/png");
	g_assert_cmpstr(final_url, ==, img);
	g_bytes_unref(body);

	/* wrong media type */
	body = safe_fetch(client, html, &options, NULL, NULL, &error);
	g_assert_null(body);
	g_assert_error(error, LRS_ERROR, LRS_ERROR_FORBIDDEN);
	g_clear_error(&error);

	/* redirect loops and scheme changes */
	body = safe_fetch(client, loop, &options, NULL, NULL, &error);
	g_assert_null(body);
	g_assert_error(error, LRS_ERROR, LRS_ERROR_FORBIDDEN);
	g_clear_error(&error);
	body = safe_fetch(client, to_file, &options, NULL, NULL, &error);
	g_assert_null(body);
	g_assert_error(error, LRS_ERROR, LRS_ERROR_FORBIDDEN);
	g_clear_error(&error);

	/* size limit */
	options.max_bytes = 3;
	body = safe_fetch(client, img, &options, NULL, NULL, &error);
	g_assert_null(body);
	g_assert_error(error, LRS_ERROR, LRS_ERROR_TOO_LARGE);
}

/* Runs one fetch on @context and returns the page (or NULL and @error). */
static LrsExtractResult *
fetch_with(
	LrsContext       *context,
	const gchar      *url,
	LrsFetchArchive   mode,
	GError          **error
){
	GAsyncResult *result = NULL;
	LrsExtractResult *page;

	lrs_context_fetch_archive_async(context, url, mode, NULL, lrs_test_store_result, &result);
	lrs_test_wait(&result);
	page = lrs_context_fetch_archive_finish(context, result, error);
	g_object_unref(result);
	return page;
}

static void
test_fetch_archive(void)
{
	g_autoptr(LrsTestServer) server = lrs_test_server_new();
	g_autofree gchar *gone = lrs_test_server_url(server, "/gone");
	g_autofree gchar *live = lrs_test_server_url(server, "/article");
	g_autofree gchar *snapshot_path = g_strdup_printf("/web/20200102030405id_/%s", gone);
	g_autofree gchar *live_snapshot_path = g_strdup_printf("/web/20200102030405id_/%s", live);
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *yaml_empty = NULL;
	g_autofree gchar *expected_archive = NULL;
	g_autoptr(LrsContext) context = NULL;
	g_autoptr(LrsContext) context_empty = NULL;
	g_autoptr(LrsContext) context_guarded = NULL;
	g_autoptr(LrsExtractResult) direct = NULL;
	g_autoptr(LrsExtractResult) archived = NULL;
	g_autoptr(LrsExtractResult) only = NULL;
	g_autoptr(LrsExtractResult) missing = NULL;
	g_autoptr(LrsExtractResult) refused = NULL;
	g_autoptr(LrsExtractResult) never = NULL;
	g_autoptr(JsonNode) doc = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GError) never_error = NULL;
	g_autoptr(GError) refused_error = NULL;

	lrs_test_server_add(server, "/gone", 404, "text/html", "<html><body>Not found</body></html>");
	lrs_test_server_add_fixture(server, "/article", 200, "text/html; charset=utf-8", "pages/article.html");
	lrs_test_server_add(server, "/wayback/available", 200, "application/json",
		"{\"url\":\"ignored\",\"archived_snapshots\":{\"closest\":{\"available\":true,"
		"\"url\":\"http://evil.example/elsewhere\",\"timestamp\":\"20200102030405\",\"status\":\"200\"}}}");
	lrs_test_server_add(server, "/none/available", 200, "application/json", "{\"archived_snapshots\":{}}");
	lrs_test_server_add_fixture(server, snapshot_path, 200, "text/html; charset=utf-8", "pages/article.html");
	lrs_test_server_add_fixture(server, live_snapshot_path, 200, "text/html; charset=utf-8", "pages/article.html");

	yaml = g_strdup_printf("safe_fetch:\n  allow_private: true\n"
	                       "archive:\n  wayback_url: \"%s/\"\n  availability_url: \"%s/wayback/available\"\n",
	                       lrs_test_server_base(server), lrs_test_server_base(server));
	yaml_empty = g_strdup_printf("safe_fetch:\n  allow_private: true\n"
	                             "archive:\n  wayback_url: \"%s\"\n  availability_url: \"%s/none/available\"\n",
	                             lrs_test_server_base(server), lrs_test_server_base(server));
	context = lrs_test_context(yaml);
	context_empty = lrs_test_context(yaml_empty);
	context_guarded = lrs_test_context(NULL);

	/* a live page is read directly, even with the fallback on */
	direct = fetch_with(context, live, LRS_FETCH_ARCHIVE_FALLBACK, &error);
	g_assert_no_error(error);
	g_assert_null(direct->archive_url);
	g_assert_cmpuint(lrs_test_server_hits(server, "/wayback/available"), ==, 0);

	/* a 404 falls back to the snapshot, always of the requested URL */
	archived = fetch_with(context, gone, LRS_FETCH_ARCHIVE_FALLBACK, &error);
	g_assert_no_error(error);
	expected_archive = g_strdup_printf("%s/web/20200102030405/%s", lrs_test_server_base(server), gone);
	g_assert_cmpstr(archived->url, ==, gone);
	g_assert_cmpstr(archived->archive_url, ==, expected_archive);
	g_assert_cmpstr(archived->archived_at, ==, "2020-01-02T03:04:05Z");
	g_assert_cmpstr(archived->title, ==, "Understanding GObject");
	doc = lrs_extract_result_to_json(archived);
	g_assert_cmpstr(json_object_get_string_member(json_node_get_object(doc), "archived_at"), ==,
	                "2020-01-02T03:04:05Z");

	/* archive-only skips the live page */
	only = fetch_with(context, live, LRS_FETCH_ARCHIVE_ONLY, &error);
	g_assert_no_error(error);
	g_assert_nonnull(only->archive_url);
	g_assert_cmpuint(lrs_test_server_hits(server, live_snapshot_path), ==, 1);

	/* without the fallback the 404 is reported as such */
	never = fetch_with(context, gone, LRS_FETCH_ARCHIVE_NEVER, &never_error);
	g_assert_null(never);
	g_assert_error(never_error, LRS_ERROR, LRS_ERROR_HTTP);

	/* no snapshot: the live error, explained */
	missing = fetch_with(context_empty, gone, LRS_FETCH_ARCHIVE_FALLBACK, &error);
	g_assert_null(missing);
	g_assert_error(error, LRS_ERROR, LRS_ERROR_HTTP);
	g_assert_nonnull(strstr(error->message, "HTTP 404"));
	g_assert_nonnull(strstr(error->message, "no archived copy"));
	g_clear_error(&error);

	/* a policy refusal is final: the archive is never asked */
	refused = fetch_with(context_guarded, gone, LRS_FETCH_ARCHIVE_FALLBACK, &refused_error);
	g_assert_null(refused);
	g_assert_error(refused_error, LRS_ERROR, LRS_ERROR_FORBIDDEN);
	g_assert_cmpuint(lrs_test_server_hits(server, "/wayback/available"), ==, 2);

	/* a public instance ignores safe_fetch.allow_private */
	{
		g_autofree gchar *yaml_public = g_strconcat("server:\n  public: true\n", yaml, NULL);
		g_autoptr(LrsContext) context_public = lrs_test_context(yaml_public);
		g_autoptr(LrsExtractResult) on_public = NULL;
		g_autoptr(GError) public_error = NULL;

		on_public = fetch_with(context_public, live, LRS_FETCH_ARCHIVE_NEVER, &public_error);
		g_assert_null(on_public);
		g_assert_error(public_error, LRS_ERROR, LRS_ERROR_FORBIDDEN);
	}
}

int
main(
	int     argc,
	char  **argv
){
	lrs_test_init(&argc, &argv);
	g_test_add_func("/ip/public", test_ip_public);
	g_test_add_func("/ip/host-local", test_host_local);
	g_test_add_func("/ip/client-resolution", test_client_resolution);
	g_test_add_func("/proxy/pool", test_proxy_pool);
	g_test_add_func("/proxy/randomized", test_proxy_randomized);
	g_test_add_func("/http/basics", test_http_basics);
	g_test_add_func("/http/limits", test_http_limits);
	g_test_add_func("/http/answers-once", test_http_answers_once);
	g_test_add_func("/http/guard-and-proxy-failure", test_http_guard_and_proxy_failure);
	g_test_add_func("/http/redirect-guard", test_http_redirect_guard);
	g_test_add_func("/safe-fetch/policy", test_safe_fetch_policy);
	g_test_add_func("/safe-fetch/allowed-private", test_safe_fetch_allowed_private);
	g_test_add_func("/fetch/archive", test_fetch_archive);
	return g_test_run();
}
