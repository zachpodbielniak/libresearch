/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-http-client.h - asynchronous outbound HTTP with limits and proxies */

#ifndef LRS_HTTP_CLIENT_H
#define LRS_HTTP_CLIENT_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <libsoup/soup.h>
#include "lrs-types.h"
#include "net/lrs-proxy-pool.h"

G_BEGIN_DECLS

/**
 * LrsHttpOptions:
 * @timeout_ms: total deadline for the request, 0 for none
 * @max_bytes: largest body accepted, 0 for unlimited
 * @max_retries: retries after a transport failure
 * @use_proxy: route through the configured proxy pool
 * @guard_private: refuse connections to non-public addresses (SSRF guard)
 * @guard_redirects: refuse a redirect to another host that lands on a
 *   non-public address, unless the request's own host is local by its
 *   spelling (lrs_host_is_local()); on by default
 * @language: (nullable): sets Accept-Language when not already present
 *
 * Per-request options for lrs_http_client_send_async().
 */
typedef struct
{
	guint          timeout_ms;
	gsize          max_bytes;
	guint          max_retries;
	gboolean       use_proxy;
	gboolean       guard_private;
	const gchar   *language;
	gboolean       guard_redirects;
} LrsHttpOptions;

#define LRS_TYPE_HTTP_CLIENT (lrs_http_client_get_type())
G_DECLARE_FINAL_TYPE(LrsHttpClient, lrs_http_client, LRS, HTTP_CLIENT, GObject)

LrsHttpClient *
lrs_http_client_new(
	LrsProxyPool         *proxies,
	const gchar * const  *user_agents
);

void
lrs_http_client_options_init(
	LrsHttpOptions  *options
);

const gchar *
lrs_http_client_pick_user_agent(
	LrsHttpClient  *self
);

void
lrs_http_client_send_async(
	LrsHttpClient         *self,
	SoupMessage           *message,
	const LrsHttpOptions  *options,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
);

GBytes *
lrs_http_client_send_finish(
	LrsHttpClient  *self,
	GAsyncResult   *result,
	GError        **error
);

LrsProxyPool *
lrs_http_client_get_proxies(
	LrsHttpClient  *self
);

G_END_DECLS

#endif /* LRS_HTTP_CLIENT_H */
