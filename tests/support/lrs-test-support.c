/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-test-support.c - shared helpers for the hermetic test suite */

#include "support/lrs-test-support.h"

#include <string.h>

typedef struct
{
	guint    status;
	gchar   *content_type;
	GBytes  *body;
	gchar   *location;
	guint    delay_ms;
	guint    hits;
	gchar   *last_body;   /* request body of the latest hit */
	gchar   *last_auth;   /* Authorization header of the latest hit */
} Route;

struct _LrsTestServer
{
	SoupServer  *server;
	GHashTable  *routes;    /* path -> Route */
	gchar       *base;
	GList       *delayed;   /* Delayed responses not sent yet */
};

static void
route_free(
	gpointer  data
){
	Route *route = data;

	g_free(route->content_type);
	if (route->body != NULL)
		g_bytes_unref(route->body);
	g_free(route->location);
	g_free(route->last_body);
	g_free(route->last_auth);
	g_free(route);
}

typedef struct
{
	LrsTestServer      *server;
	SoupServerMessage  *message;
	Route              *route;
	guint               source_id;
} Delayed;

static void
respond(
	SoupServerMessage  *message,
	Route              *route
){
	if (route->location != NULL) {
		soup_server_message_set_redirect(message, 302, route->location);
		return;
	}
	soup_server_message_set_status(message, route->status, NULL);
	if (route->body != NULL) {
		gsize len;
		const gchar *data = g_bytes_get_data(route->body, &len);

		soup_server_message_set_response(message, route->content_type, SOUP_MEMORY_COPY, data, len);
	}
}

static gboolean
respond_later(
	gpointer  user_data
){
	Delayed *d = user_data;

	d->server->delayed = g_list_remove(d->server->delayed, d);
	respond(d->message, d->route);
	soup_server_message_unpause(d->message);
	g_object_unref(d->message);
	g_free(d);
	return G_SOURCE_REMOVE;
}

static void
handler(
	SoupServer         *server,
	SoupServerMessage  *message,
	const char         *path,
	GHashTable         *query,
	gpointer            user_data
){
	LrsTestServer *self = user_data;
	Route *route = g_hash_table_lookup(self->routes, path);

	(void)server;
	(void)query;
	if (route == NULL) {
		soup_server_message_set_status(message, 404, NULL);
		return;
	}
	route->hits++;
	{
		SoupMessageBody *request_body = soup_server_message_get_request_body(message);
		g_autoptr(GBytes) flat = soup_message_body_flatten(request_body);

		g_free(route->last_body);
		route->last_body = g_strndup(g_bytes_get_data(flat, NULL), g_bytes_get_size(flat));
		g_free(route->last_auth);
		route->last_auth = g_strdup(soup_message_headers_get_one(
			soup_server_message_get_request_headers(message), "Authorization"));
	}
	if (route->delay_ms > 0) {
		Delayed *d = g_new0(Delayed, 1);

		d->server = self;
		d->message = g_object_ref(message);
		d->route = route;
		soup_server_message_pause(message);
		d->source_id = g_timeout_add(route->delay_ms, respond_later, d);
		self->delayed = g_list_prepend(self->delayed, d);
		return;
	}
	respond(message, route);
}

LrsTestServer *
lrs_test_server_new(void)
{
	LrsTestServer *self = g_new0(LrsTestServer, 1);
	g_autoptr(GError) error = NULL;
	GSList *uris;

	self->server = soup_server_new(NULL, NULL);
	self->routes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, route_free);
	soup_server_add_handler(self->server, NULL, handler, self, NULL);
	soup_server_listen_local(self->server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, &error);
	g_assert_no_error(error);
	uris = soup_server_get_uris(self->server);
	g_assert_nonnull(uris);
	self->base = g_strdup_printf("http://127.0.0.1:%d", g_uri_get_port(uris->data));
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
	return self;
}

void
lrs_test_server_free(
	LrsTestServer  *self
){
	if (self == NULL)
		return;
	/* a delayed response must not fire after its route is gone (a client
	 * that gave up early leaves it pending) */
	while (self->delayed != NULL) {
		Delayed *d = self->delayed->data;

		self->delayed = g_list_delete_link(self->delayed, self->delayed);
		g_source_remove(d->source_id);
		g_object_unref(d->message);
		g_free(d);
	}
	soup_server_disconnect(self->server);
	g_object_unref(self->server);
	g_hash_table_unref(self->routes);
	g_free(self->base);
	g_free(self);
}

void
lrs_test_server_add(
	LrsTestServer  *self,
	const gchar    *path,
	guint           status,
	const gchar    *content_type,
	const gchar    *body
){
	Route *route = g_new0(Route, 1);

	route->status = status;
	route->content_type = g_strdup(content_type);
	route->body = g_bytes_new(body != NULL ? body : "", body != NULL ? strlen(body) : 0);
	g_hash_table_replace(self->routes, g_strdup(path), route);
}

void
lrs_test_server_add_fixture(
	LrsTestServer  *self,
	const gchar    *path,
	guint           status,
	const gchar    *content_type,
	const gchar    *fixture
){
	Route *route = g_new0(Route, 1);

	route->status = status;
	route->content_type = g_strdup(content_type);
	route->body = lrs_test_fixture_bytes(fixture);
	g_hash_table_replace(self->routes, g_strdup(path), route);
}

void
lrs_test_server_add_redirect(
	LrsTestServer  *self,
	const gchar    *path,
	const gchar    *location
){
	Route *route = g_new0(Route, 1);

	route->status = 302;
	route->location = g_strdup(location);
	g_hash_table_replace(self->routes, g_strdup(path), route);
}

void
lrs_test_server_set_delay(
	LrsTestServer  *self,
	const gchar    *path,
	guint           delay_ms
){
	Route *route = g_hash_table_lookup(self->routes, path);

	g_assert_nonnull(route);
	route->delay_ms = delay_ms;
}

gchar *
lrs_test_server_url(
	LrsTestServer  *self,
	const gchar    *path
){
	return g_strconcat(self->base, path, NULL);
}

const gchar *
lrs_test_server_base(
	LrsTestServer  *self
){
	return self->base;
}

guint
lrs_test_server_hits(
	LrsTestServer  *self,
	const gchar    *path
){
	Route *route = g_hash_table_lookup(self->routes, path);

	return route != NULL ? route->hits : 0;
}

/* The body of the latest request to @path, or NULL; owned by the server. */
const gchar *
lrs_test_server_last_body(
	LrsTestServer  *self,
	const gchar    *path
){
	Route *route = g_hash_table_lookup(self->routes, path);

	return route != NULL ? route->last_body : NULL;
}

/* The Authorization header of the latest request to @path, or NULL. */
const gchar *
lrs_test_server_last_auth(
	LrsTestServer  *self,
	const gchar    *path
){
	Route *route = g_hash_table_lookup(self->routes, path);

	return route != NULL ? route->last_auth : NULL;
}

gchar *
lrs_test_fixture_path(
	const gchar  *relative
){
	return g_build_filename(LRS_TEST_SRCDIR, "fixtures", relative, NULL);
}

GBytes *
lrs_test_fixture_bytes(
	const gchar  *relative
){
	g_autofree gchar *path = lrs_test_fixture_path(relative);
	g_autoptr(GError) error = NULL;
	gchar *contents = NULL;
	gsize length = 0;

	g_file_get_contents(path, &contents, &length, &error);
	g_assert_no_error(error);
	return g_bytes_new_take(contents, length);
}

LrsEngine *
lrs_test_builtin_engine(
	const gchar  *id
){
	g_autofree gchar *path = g_strdup_printf("/org/libresearch/engines/%s.yaml", id);
	g_autoptr(GBytes) data = g_resources_lookup_data(path, 0, NULL);
	g_autoptr(GError) error = NULL;
	LrsEngine *engine;

	g_assert_nonnull(data);
	engine = lrs_declarative_engine_new_from_data(g_bytes_get_data(data, NULL),
	                                              (gssize)g_bytes_get_size(data), path, &error);
	g_assert_no_error(error);
	return engine;
}

LrsConfig *
lrs_test_config(
	const gchar  *yaml
){
	LrsConfig *config = lrs_config_new();
	g_autoptr(GError) error = NULL;

	if (yaml != NULL)
		lrs_config_load_data(config, yaml, -1, "test", &error);
	g_assert_no_error(error);
	return config;
}

LrsContext *
lrs_test_context(
	const gchar  *yaml
){
	g_autoptr(LrsConfig) config = lrs_test_config(yaml);
	g_autoptr(GError) error = NULL;
	LrsContext *context;

	context = lrs_context_new(config, NULL, LRS_CONTEXT_NO_MODULES | LRS_CONTEXT_NO_USER_ENGINES, &error);
	g_assert_no_error(error);
	return context;
}

void
lrs_test_store_result(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	GAsyncResult **slot = user_data;

	(void)source;
	*slot = g_object_ref(result);
}

/* Iterates the thread-default context until *slot is set (10 s cap). */
GAsyncResult *
lrs_test_wait(
	GAsyncResult  **slot
){
	gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

	while (*slot == NULL) {
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_main_context_iteration(g_main_context_get_thread_default(), TRUE);
	}
	return *slot;
}

static gboolean
set_flag(
	gpointer  user_data
){
	*(gboolean *)user_data = TRUE;
	return G_SOURCE_REMOVE;
}

void
lrs_test_iterate(
	guint  ms
){
	gboolean done = FALSE;

	g_timeout_add(ms, set_flag, &done);
	while (!done)
		g_main_context_iteration(NULL, TRUE);
}

static void
on_http(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	lrs_test_store_result(source, result, user_data);
}

/*
 * Performs a request while iterating the main context, so a server living
 * in this same process (WebApp, LrsTestServer) can answer it.
 */
guint
lrs_test_http(
	const gchar           *method,
	const gchar           *url,
	const gchar * const   *headers,
	const gchar           *body,
	const gchar           *content_type,
	gchar                **out_body,
	SoupMessageHeaders   **out_headers
){
	g_autoptr(SoupSession) session = soup_session_new();
	g_autoptr(SoupMessage) message = soup_message_new(method, url);
	g_autoptr(GBytes) response = NULL;
	g_autoptr(GError) error = NULL;
	GAsyncResult *result = NULL;
	guint i;

	g_assert_nonnull(message);
	{
		g_autoptr(GProxyResolver) direct = g_simple_proxy_resolver_new(NULL, NULL);

		soup_session_set_proxy_resolver(session, direct);
	}
	soup_message_add_flags(message, SOUP_MESSAGE_NO_REDIRECT);
	for (i = 0; headers != NULL && headers[i] != NULL && headers[i + 1] != NULL; i += 2)
		soup_message_headers_replace(soup_message_get_request_headers(message), headers[i], headers[i + 1]);
	if (body != NULL) {
		g_autoptr(GBytes) bytes = g_bytes_new(body, strlen(body));

		soup_message_set_request_body_from_bytes(message, content_type, bytes);
	}
	soup_session_send_and_read_async(session, message, G_PRIORITY_DEFAULT, NULL, on_http, &result);
	lrs_test_wait(&result);
	response = soup_session_send_and_read_finish(session, result, &error);
	g_object_unref(result);
	g_assert_no_error(error);
	if (out_body != NULL)
		*out_body = g_strndup(g_bytes_get_data(response, NULL), g_bytes_get_size(response));
	if (out_headers != NULL)
		*out_headers = soup_message_headers_ref(soup_message_get_response_headers(message));
	return soup_message_get_status(message);
}

gboolean
lrs_test_live(void)
{
	return g_strcmp0(g_getenv("LRS_TEST_LIVE"), "1") == 0;
}

/*
 * Common test setup: isolated XDG/HOME directories per test case, and
 * GIO's built-in "dummy" proxy resolver. GIO instantiates the default
 * resolver while building every proxy address enumerator; on a desktop
 * that is the GNOME resolver, which aborts without GSettings schemas -- and
 * the isolated XDG_DATA_DIRS hides them. libresearch itself always sets an
 * explicit resolver, so this only affects that throwaway instance.
 */
void
lrs_test_init(
	int     *argc,
	char  ***argv
){
	g_setenv("GIO_USE_PROXY_RESOLVER", "dummy", TRUE);
	g_setenv("GSETTINGS_BACKEND", "memory", TRUE);
	g_unsetenv("LIBRESEARCH_CONFIG");
	g_unsetenv("LIBRESEARCH_SERVER");
	g_unsetenv("LIBRESEARCH_TOKEN");
	g_test_init(argc, argv, G_TEST_OPTION_ISOLATE_DIRS, NULL);
}

/*
 * Suites that deliberately provoke logged problems (broken modules, bad
 * user engines) keep criticals fatal but let warnings through.
 */
void
lrs_test_allow_warnings(void)
{
	g_log_set_always_fatal((GLogLevelFlags)(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL));
}
