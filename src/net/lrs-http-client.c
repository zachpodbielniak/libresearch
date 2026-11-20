/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-http-client.c - asynchronous outbound HTTP with limits and proxies */

#include "lrs-error.h"
#include "net/lrs-http-client.h"
#include "net/lrs-ip-filter.h"

#include <string.h>

/* Used when http.user_agents is empty: current desktop browsers, so
 * engines serve their normal HTML instead of a bot page. */
static const gchar * const default_user_agents[] = {
	"Mozilla/5.0 (X11; Linux x86_64; rv:140.0) Gecko/20100101 Firefox/140.0",
	"Mozilla/5.0 (Windows NT 10.0; Win64; x64; rv:140.0) Gecko/20100101 Firefox/140.0",
	"Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/138.0.0.0 Safari/537.36",
	"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/138.0.0.0 Safari/537.36",
	"Mozilla/5.0 (Macintosh; Intel Mac OS X 14_5) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/17.5 Safari/605.1.15",
	NULL
};

#define READ_CHUNK (16384)

struct _LrsHttpClient
{
	GObject        parent_instance;

	SoupSession   *direct;
	GHashTable    *proxy_sessions;   /* proxy uri -> SoupSession */
	LrsProxyPool  *proxies;
	GStrv          user_agents;
	GMutex         lock;
};

G_DEFINE_FINAL_TYPE(LrsHttpClient, lrs_http_client, G_TYPE_OBJECT)

static void
lrs_http_client_dispose(GObject *object)
{
	LrsHttpClient *self = LRS_HTTP_CLIENT(object);

	if (self->direct != NULL)
		soup_session_abort(self->direct);
	g_clear_object(&self->direct);
	g_clear_pointer(&self->proxy_sessions, g_hash_table_unref);
	g_clear_object(&self->proxies);
	G_OBJECT_CLASS(lrs_http_client_parent_class)->dispose(object);
}

static void
lrs_http_client_finalize(GObject *object)
{
	LrsHttpClient *self = LRS_HTTP_CLIENT(object);

	g_strfreev(self->user_agents);
	g_mutex_clear(&self->lock);
	G_OBJECT_CLASS(lrs_http_client_parent_class)->finalize(object);
}

static void
lrs_http_client_class_init(LrsHttpClientClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = lrs_http_client_dispose;
	object_class->finalize = lrs_http_client_finalize;
}

static SoupSession *
new_session(
	const gchar  *proxy
){
	SoupSession *session;

	session = soup_session_new_with_options("max-conns", 64, "max-conns-per-host", 6,
	                                        "timeout", 60, "idle-timeout", 60, NULL);
	{
		/*
		 * Always an explicit resolver. A NULL resolver makes GIO fall back
		 * to g_proxy_resolver_get_default(), i.e. the desktop's proxy
		 * settings, so "direct" would not be direct. A simple resolver
		 * with no default proxy really connects directly.
		 */
		g_autoptr(GProxyResolver) resolver = g_simple_proxy_resolver_new(proxy, NULL);

		soup_session_set_proxy_resolver(session, resolver);
	}
	return session;
}

static void
lrs_http_client_init(LrsHttpClient *self)
{
	g_mutex_init(&self->lock);
	self->direct = new_session(NULL);
	self->proxy_sessions = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
}

/**
 * lrs_http_client_new:
 * @proxies: (nullable): a proxy pool; empty or %NULL means direct
 * @user_agents: (nullable) (array zero-terminated=1): User-Agent rotation
 *
 * Returns: (transfer full): a new #LrsHttpClient
 */
LrsHttpClient *
lrs_http_client_new(
	LrsProxyPool         *proxies,
	const gchar * const  *user_agents
){
	LrsHttpClient *self;

	self = g_object_new(LRS_TYPE_HTTP_CLIENT, NULL);
	self->proxies = proxies != NULL ? g_object_ref(proxies) : NULL;
	self->user_agents = g_strdupv((gchar **)((user_agents != NULL && user_agents[0] != NULL)
	                                          ? user_agents : default_user_agents));
	return self;
}

/**
 * lrs_http_client_options_init:
 * @options: (out caller-allocates): options to initialize
 *
 * Fills in defaults: 10 s deadline, 4 MiB limit, one retry, proxied,
 * no private-address guard, and the redirect guard on.
 */
void
lrs_http_client_options_init(
	LrsHttpOptions  *options
){
	g_return_if_fail(options != NULL);
	memset(options, 0, sizeof *options);
	options->timeout_ms = 10000;
	options->max_bytes = 4 * 1024 * 1024;
	options->max_retries = 1;
	options->use_proxy = TRUE;
	options->guard_redirects = TRUE;
}

/**
 * lrs_http_client_get_proxies:
 * @self: a #LrsHttpClient
 *
 * Returns: (transfer none) (nullable): the proxy pool
 */
LrsProxyPool *
lrs_http_client_get_proxies(
	LrsHttpClient  *self
){
	g_return_val_if_fail(LRS_IS_HTTP_CLIENT(self), NULL);
	return self->proxies;
}

/**
 * lrs_http_client_pick_user_agent:
 * @self: a #LrsHttpClient
 *
 * Returns: (transfer none): a User-Agent chosen at random from the rotation
 */
const gchar *
lrs_http_client_pick_user_agent(
	LrsHttpClient  *self
){
	guint n;

	g_return_val_if_fail(LRS_IS_HTTP_CLIENT(self), default_user_agents[0]);
	n = g_strv_length(self->user_agents);
	return self->user_agents[g_random_int_range(0, (gint32)n)];
}

/* A session per proxy is cached; credential-randomized proxies get a
 * throwaway session each time (that is the point of isolation). */
static SoupSession *
session_for(
	LrsHttpClient  *self,
	const gchar    *proxy,
	gboolean        cacheable
){
	SoupSession *session;

	if (proxy == NULL)
		return g_object_ref(self->direct);
	if (!cacheable)
		return new_session(proxy);

	g_mutex_lock(&self->lock);
	session = g_hash_table_lookup(self->proxy_sessions, proxy);
	if (session == NULL) {
		session = new_session(proxy);
		g_hash_table_insert(self->proxy_sessions, g_strdup(proxy), session);
	}
	g_object_ref(session);
	g_mutex_unlock(&self->lock);
	return session;
}

/* ------------------------------------------------------------------------ */
/* One send operation                                                       */
/* ------------------------------------------------------------------------ */

typedef struct
{
	LrsHttpClient  *client;
	SoupMessage    *message;
	LrsHttpOptions  options;
	gchar          *language;
	GTask          *task;             /* borrowed: alive while an attempt is in flight */
	gboolean        returned;         /* the task has answered; late callbacks only clean up */
	GCancellable   *cancellable;      /* ours: cancelled on timeout/guard/parent */
	GCancellable   *parent;           /* the caller's, may be NULL */
	gulong          parent_handler;
	GSource        *timeout;
	GSource        *cancel_idle;      /* answers a caller's cancellation */
	gulong          network_handler;
	gulong          restarted_handler;
	gboolean        timed_out;
	gboolean        peer_blocked;
	gboolean        redirect_blocked; /* the blocked peer was reached by a redirect */
	gchar          *blocked_address;
	gchar          *origin_host;      /* the request's host before any redirect */
	guint           attempt;
	gchar          *proxy;
	SoupSession    *session;
	GInputStream   *stream;
	GByteArray     *buffer;
} SendData;

static void
send_data_free(
	gpointer  data
){
	SendData *d = data;

	if (d->timeout != NULL) {
		g_source_destroy(d->timeout);
		g_source_unref(d->timeout);
	}
	if (d->cancel_idle != NULL) {
		g_source_destroy(d->cancel_idle);
		g_source_unref(d->cancel_idle);
	}
	if (d->parent != NULL && d->parent_handler != 0)
		g_cancellable_disconnect(d->parent, d->parent_handler);
	if (d->network_handler != 0)
		g_signal_handler_disconnect(d->message, d->network_handler);
	if (d->restarted_handler != 0)
		g_signal_handler_disconnect(d->message, d->restarted_handler);
	g_clear_object(&d->parent);
	g_clear_object(&d->cancellable);
	g_clear_object(&d->stream);
	g_clear_object(&d->session);
	g_clear_object(&d->message);
	g_clear_object(&d->client);
	g_free(d->language);
	g_free(d->proxy);
	g_free(d->blocked_address);
	g_free(d->origin_host);
	if (d->buffer != NULL)
		g_byte_array_unref(d->buffer);
	g_free(d);
}

static void start_attempt(GTask *task);

/*
 * The deadline and a caller's cancellation answer the task at once, not
 * when libsoup gets round to failing the request: a cancelled HTTP/2
 * request is only completed when the server finally responds (seen at
 * 50 s behind Cloudflare), which made a 4 s engine timeout last a
 * minute. The request is still cancelled; its late callbacks find the
 * task answered (d->returned) and only clean up.
 */
static gboolean
on_timeout(
	gpointer  user_data
){
	SendData *d = user_data;

	d->timed_out = TRUE;
	g_cancellable_cancel(d->cancellable);
	if (!d->returned) {
		d->returned = TRUE;
		g_task_return_new_error(d->task, LRS_ERROR, LRS_ERROR_TIMEOUT, "timed out after %u ms",
		                        d->options.timeout_ms);
	}
	return G_SOURCE_REMOVE;
}

static gboolean
on_cancel_idle(
	gpointer  user_data
){
	SendData *d = user_data;

	if (!d->returned) {
		d->returned = TRUE;
		g_task_return_new_error(d->task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Operation was cancelled");
	}
	return G_SOURCE_REMOVE;
}

static void
on_parent_cancelled(
	GCancellable  *parent,
	gpointer       user_data
){
	SendData *d = user_data;

	(void)parent;
	g_cancellable_cancel(d->cancellable);
	/* answer from an idle callback: never re-enter the caller from inside
	 * its own g_cancellable_cancel() */
	if (d->cancel_idle == NULL) {
		d->cancel_idle = g_idle_source_new();
		g_source_set_callback(d->cancel_idle, on_cancel_idle, d, NULL);
		g_source_attach(d->cancel_idle, g_task_get_context(d->task));
	}
}

/*
 * SSRF guards for direct connections: once the TCP connection is up (and
 * before any request bytes are written) check the actual peer address.
 * This looks at where we really connected rather than at what a name
 * resolved to, so it also covers DNS rebinding.
 *
 * guard_private refuses every non-public peer, on every redirect hop.
 * guard_redirects only refuses a non-public peer reached after a redirect
 * moved the request to another host: a public engine or instance must not
 * be able to bounce us into the local network, while a request aimed at a
 * private host on purpose (a self-hosted engine) still works.
 */
static void
on_network_event(
	SoupMessage         *message,
	GSocketClientEvent   event,
	GIOStream           *connection,
	gpointer             user_data
){
	SendData *d = user_data;
	g_autoptr(GSocketAddress) remote = NULL;
	GInetAddress *address;
	gboolean redirected;
	GUri *uri;

	if (event != G_SOCKET_CLIENT_CONNECTED || d->proxy != NULL ||
	    !G_IS_SOCKET_CONNECTION(connection))
		return;
	remote = g_socket_connection_get_remote_address(G_SOCKET_CONNECTION(connection), NULL);
	if (remote == NULL || !G_IS_INET_SOCKET_ADDRESS(remote))
		return;
	address = g_inet_socket_address_get_address(G_INET_SOCKET_ADDRESS(remote));
	if (lrs_ip_is_public(address))
		return;

	/* a private peer: always refused under guard_private; under
	 * guard_redirects only once a redirect changed the host */
	uri = soup_message_get_uri(message);
	redirected = uri == NULL || g_ascii_strcasecmp(g_uri_get_host(uri) != NULL ? g_uri_get_host(uri) : "",
	                                               d->origin_host != NULL ? d->origin_host : "") != 0;
	if (!d->options.guard_private && !redirected)
		return;
	d->peer_blocked = TRUE;
	d->redirect_blocked = !d->options.guard_private;
	g_free(d->blocked_address);
	d->blocked_address = g_inet_address_to_string(address);
	g_cancellable_cancel(d->cancellable);
}

/*
 * The redirect guard's check by spelling: libsoup moves the message to the
 * new URL and restarts it. A target that is local by its spelling (an
 * address literal such as 127.0.0.1, localhost, *.lan) is refused here,
 * before a pooled keep-alive connection to it could be reused without a
 * new connect event for on_network_event() to see.
 */
static void
on_restarted(
	SoupMessage  *message,
	gpointer      user_data
){
	SendData *d = user_data;
	GUri *uri = soup_message_get_uri(message);
	const gchar *host = uri != NULL ? g_uri_get_host(uri) : NULL;

	if (d->proxy != NULL || host == NULL ||
	    g_ascii_strcasecmp(host, d->origin_host != NULL ? d->origin_host : "") == 0 ||
	    !lrs_host_is_local(host))
		return;
	d->peer_blocked = TRUE;
	d->redirect_blocked = TRUE;
	g_free(d->blocked_address);
	d->blocked_address = g_strdup(host);
	g_cancellable_cancel(d->cancellable);
}

/* Maps a failure to the error the caller sees and decides on a retry. */
static void
finish_with_error(
	GTask   *task,
	GError  *error
){
	SendData *d = g_task_get_task_data(task);

	/* every path below answers the task, except a retry */
	d->returned = TRUE;
	if (d->peer_blocked) {
		if (d->redirect_blocked)
			g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_FORBIDDEN,
			                        "refusing a redirect from %s to non-public address %s",
			                        d->origin_host != NULL ? d->origin_host : "?",
			                        d->blocked_address != NULL ? d->blocked_address : "?");
		else
			g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_FORBIDDEN,
			                        "refusing to connect to non-public address %s",
			                        d->blocked_address != NULL ? d->blocked_address : "?");
		g_error_free(error);
		return;
	}
	if (d->timed_out) {
		g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_TIMEOUT,
		                        "timed out after %u ms", d->options.timeout_ms);
		g_error_free(error);
		return;
	}
	if (d->parent != NULL && g_cancellable_is_cancelled(d->parent)) {
		g_task_return_error(task, error);
		return;
	}
	if (error->domain == LRS_ERROR) {
		g_task_return_error(task, error);
		return;
	}

	/* a transport failure: blame the proxy and maybe retry elsewhere */
	if (d->proxy != NULL && d->client->proxies != NULL)
		lrs_proxy_pool_record_failure(d->client->proxies, d->proxy);
	if (d->attempt < d->options.max_retries) {
		g_debug("http: %s failed (%s), retrying", g_uri_get_host(soup_message_get_uri(d->message)),
		        error->message);
		g_error_free(error);
		d->returned = FALSE;
		d->attempt++;
		start_attempt(task);
		return;
	}
	g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_NETWORK, "%s", error->message);
	g_error_free(error);
}

static void
on_read(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	GTask *task = user_data;
	SendData *d = g_task_get_task_data(task);
	GError *error = NULL;
	GBytes *chunk;

	chunk = g_input_stream_read_bytes_finish(G_INPUT_STREAM(source), result, &error);
	if (d->returned) {
		/* answered already (deadline or cancellation): just let go */
		if (chunk != NULL)
			g_bytes_unref(chunk);
		g_clear_error(&error);
		g_input_stream_close_async(d->stream, G_PRIORITY_DEFAULT, NULL, NULL, NULL);
		g_object_unref(task);
		return;
	}
	if (chunk == NULL) {
		finish_with_error(task, error);
		g_object_unref(task);
		return;
	}
	if (g_bytes_get_size(chunk) == 0) {
		/* EOF: done */
		g_bytes_unref(chunk);
		if (d->proxy != NULL && d->client->proxies != NULL)
			lrs_proxy_pool_record_success(d->client->proxies, d->proxy);
		g_input_stream_close_async(d->stream, G_PRIORITY_DEFAULT, NULL, NULL, NULL);
		d->returned = TRUE;
		g_task_return_pointer(task, g_byte_array_free_to_bytes(g_steal_pointer(&d->buffer)),
		                      (GDestroyNotify)g_bytes_unref);
		g_object_unref(task);
		return;
	}
	g_byte_array_append(d->buffer, g_bytes_get_data(chunk, NULL), (guint)g_bytes_get_size(chunk));
	g_bytes_unref(chunk);
	if (d->options.max_bytes > 0 && d->buffer->len > d->options.max_bytes) {
		g_cancellable_cancel(d->cancellable);
		d->returned = TRUE;
		g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_TOO_LARGE,
		                        "response larger than %" G_GSIZE_FORMAT " bytes",
		                        d->options.max_bytes);
		g_object_unref(task);
		return;
	}
	g_input_stream_read_bytes_async(d->stream, READ_CHUNK, G_PRIORITY_DEFAULT,
	                                d->cancellable, on_read, task);
}

static void
on_sent(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	GTask *task = user_data;
	SendData *d = g_task_get_task_data(task);
	GError *error = NULL;
	GInputStream *stream;
	goffset declared;

	stream = soup_session_send_finish(SOUP_SESSION(source), result, &error);
	if (d->returned) {
		/* answered already (deadline or cancellation): just let go */
		if (stream != NULL) {
			g_input_stream_close_async(stream, G_PRIORITY_DEFAULT, NULL, NULL, NULL);
			g_object_unref(stream);
		}
		g_clear_error(&error);
		g_object_unref(task);
		return;
	}
	if (stream == NULL) {
		finish_with_error(task, error);
		g_object_unref(task);
		return;
	}
	g_clear_object(&d->stream);
	d->stream = stream;

	/* refuse an oversized body before reading it when the size is declared */
	declared = soup_message_headers_get_content_length(
		soup_message_get_response_headers(d->message));
	if (d->options.max_bytes > 0 && declared > 0 && (gsize)declared > d->options.max_bytes) {
		g_cancellable_cancel(d->cancellable);
		d->returned = TRUE;
		g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_TOO_LARGE,
		                        "response declares %" G_GOFFSET_FORMAT " bytes, limit is %"
		                        G_GSIZE_FORMAT, declared, d->options.max_bytes);
		g_object_unref(task);
		return;
	}
	if (d->buffer != NULL)
		g_byte_array_unref(d->buffer);
	d->buffer = g_byte_array_new();
	g_input_stream_read_bytes_async(stream, READ_CHUNK, G_PRIORITY_DEFAULT,
	                                d->cancellable, on_read, task);
}

static void
start_attempt(
	GTask  *task
){
	SendData *d = g_task_get_task_data(task);
	LrsProxyPool *pool = d->client->proxies;
	gchar *previous;

	previous = g_steal_pointer(&d->proxy);
	if (d->options.use_proxy && pool != NULL && lrs_proxy_pool_get_size(pool) > 0)
		d->proxy = lrs_proxy_pool_pick(pool, previous);
	g_free(previous);

	g_clear_object(&d->session);
	/* a proxy with randomized credentials has a different URI every pick */
	d->session = session_for(d->client, d->proxy,
	                         pool == NULL || !lrs_proxy_pool_get_randomize(pool));
	/* each in-flight attempt owns a reference, released by its callback */
	soup_session_send_async(d->session, d->message, G_PRIORITY_DEFAULT, d->cancellable,
	                        on_sent, g_object_ref(task));
}

/**
 * lrs_http_client_send_async:
 * @self: a #LrsHttpClient
 * @message: the request; User-Agent and Accept-Language are filled in
 *   when absent
 * @options: (nullable): request options, %NULL for the defaults
 * @cancellable: (nullable): a #GCancellable
 * @callback: called when the body has been read or the request failed
 * @user_data: data for @callback
 *
 * Sends @message and reads the whole body within the deadline and size
 * limit. Any HTTP status is a success at this level; inspect
 * soup_message_get_status() on @message. Transport failures are retried
 * up to @options->max_retries times, through a different proxy when a
 * pool is configured.
 */
void
lrs_http_client_send_async(
	LrsHttpClient         *self,
	SoupMessage           *message,
	const LrsHttpOptions  *options,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	SoupMessageHeaders *headers;
	LrsHttpOptions defaults;
	GTask *task;
	SendData *d;

	g_return_if_fail(LRS_IS_HTTP_CLIENT(self));
	g_return_if_fail(SOUP_IS_MESSAGE(message));

	if (options == NULL) {
		lrs_http_client_options_init(&defaults);
		options = &defaults;
	}

	d = g_new0(SendData, 1);
	d->client = g_object_ref(self);
	d->message = g_object_ref(message);
	d->options = *options;
	d->language = g_strdup(options->language);
	d->options.language = d->language;
	d->cancellable = g_cancellable_new();

	headers = soup_message_get_request_headers(message);
	if (soup_message_headers_get_one(headers, "User-Agent") == NULL)
		soup_message_headers_replace(headers, "User-Agent", lrs_http_client_pick_user_agent(self));
	if (soup_message_headers_get_one(headers, "Accept") == NULL)
		soup_message_headers_replace(headers, "Accept",
		                             "text/html,application/xhtml+xml,application/xml;q=0.9,"
		                             "application/json;q=0.9,*/*;q=0.8");
	if (soup_message_headers_get_one(headers, "Accept-Language") == NULL) {
		g_autofree gchar *lang = g_strdup_printf("%s,en;q=0.5",
		                                         d->language != NULL ? d->language : "en-US");

		soup_message_headers_replace(headers, "Accept-Language", lang);
	}

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lrs_http_client_send_async);
	g_task_set_task_data(task, d, send_data_free);
	/* the task itself must not cancel-short-circuit: we map cancellation */
	g_task_set_check_cancellable(task, FALSE);
	d->task = task;
	if (cancellable != NULL) {
		d->parent = g_object_ref(cancellable);
		d->parent_handler = g_cancellable_connect(cancellable, G_CALLBACK(on_parent_cancelled), d, NULL);
	}

	/* the host before any redirect, for the redirect guard */
	if (soup_message_get_uri(message) != NULL)
		d->origin_host = g_strdup(g_uri_get_host(soup_message_get_uri(message)));
	if (d->options.guard_private ||
	    (d->options.guard_redirects && !lrs_host_is_local(d->origin_host)))
		d->network_handler = g_signal_connect(message, "network-event",
		                                      G_CALLBACK(on_network_event), d);
	if (!d->options.guard_private && d->options.guard_redirects && !lrs_host_is_local(d->origin_host))
		d->restarted_handler = g_signal_connect(message, "restarted", G_CALLBACK(on_restarted), d);
	if (d->options.timeout_ms > 0) {
		d->timeout = g_timeout_source_new(d->options.timeout_ms);
		g_source_set_callback(d->timeout, on_timeout, d, NULL);
		g_source_attach(d->timeout, g_main_context_get_thread_default());
	}

	start_attempt(task);
	g_object_unref(task);
}

/**
 * lrs_http_client_send_finish:
 * @self: a #LrsHttpClient
 * @result: the #GAsyncResult
 * @error: return location for a #GError: %LRS_ERROR_TIMEOUT,
 *   %LRS_ERROR_TOO_LARGE, %LRS_ERROR_FORBIDDEN (guard), %LRS_ERROR_NETWORK,
 *   or %G_IO_ERROR_CANCELLED when the caller cancelled
 *
 * Returns: (transfer full) (nullable): the response body
 */
GBytes *
lrs_http_client_send_finish(
	LrsHttpClient  *self,
	GAsyncResult   *result,
	GError        **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}
