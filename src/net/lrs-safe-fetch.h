/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-safe-fetch.h - fetching user-supplied URLs behind an SSRF guard */

#ifndef LRS_SAFE_FETCH_H
#define LRS_SAFE_FETCH_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include "net/lrs-http-client.h"

G_BEGIN_DECLS

/**
 * LrsSafeFetchOptions:
 * @max_bytes: body size limit
 * @timeout_ms: deadline per hop
 * @max_redirects: redirects followed, each re-validated
 * @allow_private: permit loopback/private/link-local targets
 * @require_type_prefix: (nullable): e.g. "image/"; other types are refused
 * @user_agent: (nullable): a User-Agent of the caller's own, for services
 *   that ask clients to identify themselves (Wikimedia, Reddit); %NULL
 *   uses the http.user_agents rotation
 * @accept: (nullable): an Accept header; %NULL sends none of our own
 *
 * Options for lrs_safe_fetch_async(). Zero-initialise the struct, so
 * fields added later start unset.
 */
typedef struct
{
	gsize          max_bytes;
	guint          timeout_ms;
	guint          max_redirects;
	gboolean       allow_private;
	const gchar   *require_type_prefix;
	const gchar   *user_agent;
	const gchar   *accept;
} LrsSafeFetchOptions;

void
lrs_safe_fetch_async(
	LrsHttpClient              *http,
	const gchar                *url,
	const LrsSafeFetchOptions  *options,
	GCancellable               *cancellable,
	GAsyncReadyCallback         callback,
	gpointer                    user_data
);

GBytes *
lrs_safe_fetch_finish(
	GAsyncResult  *result,
	gchar        **out_content_type,
	gchar        **out_final_url,
	GError       **error
);

gboolean
lrs_safe_fetch_check_url(
	const gchar  *url,
	GError      **error
);

G_END_DECLS

#endif /* LRS_SAFE_FETCH_H */
