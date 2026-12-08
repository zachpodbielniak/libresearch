/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-safe-fetch.c - fetching user-supplied URLs behind an SSRF guard */

#include "lrs-error.h"
#include "net/lrs-safe-fetch.h"
#include "net/lrs-ip-filter.h"

#include <string.h>

/*
 * Every URL that arrives from a request (the image proxy, /api/v1/fetch,
 * `libresearch fetch`) goes through here. Defence in depth, per hop:
 *
 * 1. Only http/https, no userinfo, a host present.
 * 2. Unless private targets are allowed, an IP-literal host must be public
 *    and a name must resolve only to public addresses (so a proxied fetch,
 *    where we never see the peer, is still checked).
 * 3. The HTTP client re-checks the actual connected peer for direct
 *    connections, which defeats DNS rebinding between steps 2 and 3.
 * 4. Redirects are never followed automatically: each Location is
 *    resolved and goes through steps 1-3 again, up to max_redirects.
 * 5. Size and time limits, and optionally a required media type.
 */

typedef struct
{
	LrsHttpClient        *http;
	LrsSafeFetchOptions   options;
	gchar                *type_prefix;
	gchar                *user_agent;
	gchar                *accept;
	gchar                *url;
	guint                 hops;
	SoupMessage          *message;
	gchar                *content_type;
} FetchState;

static void
fetch_state_free(
	gpointer  data
){
	FetchState *s = data;

	g_clear_object(&s->http);
	g_clear_object(&s->message);
	g_free(s->type_prefix);
	g_free(s->user_agent);
	g_free(s->accept);
	g_free(s->url);
	g_free(s->content_type);
	g_free(s);
}

/**
 * lrs_safe_fetch_check_url:
 * @url: a URL from an untrusted source
 * @error: return location for a #GError
 *
 * The syntactic part of the guard (step 1).
 *
 * Returns: %TRUE if @url may be fetched
 */
gboolean
lrs_safe_fetch_check_url(
	const gchar  *url,
	GError      **error
){
	g_autoptr(GUri) uri = NULL;
	const gchar *scheme;

	if (url == NULL || strlen(url) > 4096) {
		g_set_error_literal(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT, "missing or oversized URL");
		return FALSE;
	}
	uri = g_uri_parse(url, G_URI_FLAGS_ENCODED, NULL);
	if (uri == NULL) {
		g_set_error_literal(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT, "invalid URL");
		return FALSE;
	}
	scheme = g_uri_get_scheme(uri);
	if (g_ascii_strcasecmp(scheme, "http") != 0 && g_ascii_strcasecmp(scheme, "https") != 0) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_FORBIDDEN, "scheme '%s' is not allowed", scheme);
		return FALSE;
	}
	if (g_uri_get_host(uri) == NULL || g_uri_get_host(uri)[0] == '\0') {
		g_set_error_literal(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT, "URL has no host");
		return FALSE;
	}
	if (g_uri_get_userinfo(uri) != NULL) {
		g_set_error_literal(error, LRS_ERROR, LRS_ERROR_FORBIDDEN, "credentials in URLs are not allowed");
		return FALSE;
	}
	return TRUE;
}

static void start_hop(GTask *task);

static void
on_sent(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	GTask *task = user_data;
	FetchState *s = g_task_get_task_data(task);
	g_autoptr(GBytes) body = NULL;
	GError *error = NULL;
	guint status;
	const gchar *type;

	body = lrs_http_client_send_finish(LRS_HTTP_CLIENT(source), result, &error);
	if (body == NULL) {
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	status = soup_message_get_status(s->message);
	if (SOUP_STATUS_IS_REDIRECTION(status)) {
		const gchar *location = soup_message_headers_get_one(
			soup_message_get_response_headers(s->message), "Location");
		gchar *next;

		if (location == NULL) {
			g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_HTTP, "redirect without Location");
			g_object_unref(task);
			return;
		}
		if (++s->hops > s->options.max_redirects) {
			g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_FORBIDDEN, "too many redirects");
			g_object_unref(task);
			return;
		}
		next = g_uri_resolve_relative(s->url, location, G_URI_FLAGS_ENCODED, NULL);
		if (next == NULL) {
			g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_HTTP, "invalid redirect target");
			g_object_unref(task);
			return;
		}
		g_free(s->url);
		s->url = next;
		start_hop(task);
		return;
	}
	if (!SOUP_STATUS_IS_SUCCESSFUL(status)) {
		g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_HTTP, "HTTP %u", status);
		g_object_unref(task);
		return;
	}
	type = soup_message_headers_get_content_type(soup_message_get_response_headers(s->message), NULL);
	if (s->type_prefix != NULL && (type == NULL || !g_str_has_prefix(type, s->type_prefix))) {
		g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_FORBIDDEN,
		                        "refusing content type '%s' (expected %s*)",
		                        type != NULL ? type : "none", s->type_prefix);
		g_object_unref(task);
		return;
	}
	g_free(s->content_type);
	s->content_type = g_strdup(type);
	g_task_return_pointer(task, g_steal_pointer(&body), (GDestroyNotify)g_bytes_unref);
	g_object_unref(task);
}

static void
send_hop(
	GTask  *task
){
	FetchState *s = g_task_get_task_data(task);
	LrsHttpOptions options;

	g_clear_object(&s->message);
	s->message = soup_message_new("GET", s->url);
	if (s->message == NULL) {
		g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT, "invalid URL");
		g_object_unref(task);
		return;
	}
	soup_message_add_flags(s->message, SOUP_MESSAGE_NO_REDIRECT);
	/* the caller's own identification and media type, on every hop */
	if (s->options.user_agent != NULL)
		soup_message_headers_replace(soup_message_get_request_headers(s->message), "User-Agent",
		                             s->options.user_agent);
	if (s->options.accept != NULL)
		soup_message_headers_replace(soup_message_get_request_headers(s->message), "Accept",
		                             s->options.accept);
	lrs_http_client_options_init(&options);
	options.timeout_ms = s->options.timeout_ms;
	options.max_bytes = s->options.max_bytes;
	options.max_retries = 0;
	options.guard_private = !s->options.allow_private;
	lrs_http_client_send_async(s->http, s->message, &options, g_task_get_cancellable(task),
	                           on_sent, task);
}

static void
on_resolved(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	GTask *task = user_data;
	GList *addresses;
	GList *l;
	GError *error = NULL;

	addresses = g_resolver_lookup_by_name_finish(G_RESOLVER(source), result, &error);
	if (addresses == NULL) {
		g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_NETWORK, "cannot resolve host: %s",
		                        error != NULL ? error->message : "no addresses");
		g_clear_error(&error);
		g_object_unref(task);
		return;
	}
	for (l = addresses; l != NULL; l = l->next) {
		if (!lrs_ip_is_public(G_INET_ADDRESS(l->data))) {
			g_autofree gchar *text = g_inet_address_to_string(G_INET_ADDRESS(l->data));

			g_resolver_free_addresses(addresses);
			g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_FORBIDDEN,
			                        "host resolves to non-public address %s", text);
			g_object_unref(task);
			return;
		}
	}
	g_resolver_free_addresses(addresses);
	send_hop(task);
}

static void
start_hop(
	GTask  *task
){
	FetchState *s = g_task_get_task_data(task);
	g_autoptr(GUri) uri = NULL;
	g_autoptr(GInetAddress) literal = NULL;
	g_autoptr(GResolver) resolver = NULL;
	GError *error = NULL;
	const gchar *host;

	if (!lrs_safe_fetch_check_url(s->url, &error)) {
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	if (s->options.allow_private) {
		send_hop(task);
		return;
	}
	uri = g_uri_parse(s->url, G_URI_FLAGS_ENCODED, NULL);
	host = g_uri_get_host(uri);
	literal = g_inet_address_new_from_string(host);
	if (literal != NULL) {
		if (!lrs_ip_is_public(literal)) {
			g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_FORBIDDEN,
			                        "refusing non-public address %s", host);
			g_object_unref(task);
			return;
		}
		send_hop(task);
		return;
	}
	if (g_ascii_strcasecmp(host, "localhost") == 0 || g_str_has_suffix(host, ".localhost") ||
	    g_str_has_suffix(host, ".local") || g_str_has_suffix(host, ".internal")) {
		g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_FORBIDDEN,
		                        "refusing local host name %s", host);
		g_object_unref(task);
		return;
	}
	resolver = g_resolver_get_default();
	g_resolver_lookup_by_name_async(resolver, host, g_task_get_cancellable(task), on_resolved, task);
}

/**
 * lrs_safe_fetch_async:
 * @http: the HTTP client
 * @url: an untrusted URL
 * @options: limits and policy
 * @cancellable: (nullable): a #GCancellable
 * @callback: completion callback
 * @user_data: data for @callback
 *
 * Fetches @url with the guard described at the top of this file.
 */
void
lrs_safe_fetch_async(
	LrsHttpClient              *http,
	const gchar                *url,
	const LrsSafeFetchOptions  *options,
	GCancellable               *cancellable,
	GAsyncReadyCallback         callback,
	gpointer                    user_data
){
	GTask *task;
	FetchState *s;

	g_return_if_fail(LRS_IS_HTTP_CLIENT(http));
	g_return_if_fail(options != NULL);

	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, lrs_safe_fetch_async);
	s = g_new0(FetchState, 1);
	s->http = g_object_ref(http);
	s->options = *options;
	s->type_prefix = g_strdup(options->require_type_prefix);
	s->options.require_type_prefix = s->type_prefix;
	s->user_agent = g_strdup(options->user_agent);
	s->options.user_agent = s->user_agent;
	s->accept = g_strdup(options->accept);
	s->options.accept = s->accept;
	s->url = g_strdup(url);
	g_task_set_task_data(task, s, fetch_state_free);
	start_hop(task);
}

/**
 * lrs_safe_fetch_finish:
 * @result: the #GAsyncResult
 * @out_content_type: (out) (optional) (transfer full) (nullable): media type
 * @out_final_url: (out) (optional) (transfer full): the URL after redirects
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the body
 */
GBytes *
lrs_safe_fetch_finish(
	GAsyncResult  *result,
	gchar        **out_content_type,
	gchar        **out_final_url,
	GError       **error
){
	FetchState *s = g_task_get_task_data(G_TASK(result));
	GBytes *body;

	body = g_task_propagate_pointer(G_TASK(result), error);
	if (out_content_type != NULL)
		*out_content_type = body != NULL ? g_strdup(s->content_type) : NULL;
	if (out_final_url != NULL)
		*out_final_url = body != NULL ? g_strdup(s->url) : NULL;
	return body;
}
