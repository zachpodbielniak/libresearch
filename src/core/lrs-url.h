/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-url.h - URL normalization, unwrapping and display helpers */

#ifndef LRS_URL_H
#define LRS_URL_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <glib.h>

G_BEGIN_DECLS

gboolean
lrs_url_is_http(
	const gchar  *url
);

gchar *
lrs_url_normalize(
	const gchar  *url
);

gchar *
lrs_url_get_host(
	const gchar  *url
);

gchar *
lrs_url_wayback(
	const gchar  *base,
	const gchar  *url,
	const gchar  *timestamp
);

gchar *
lrs_url_archive_today(
	const gchar  *base,
	const gchar  *url
);

gchar *
lrs_url_display(
	const gchar  *url
);

gchar *
lrs_url_resolve(
	const gchar  *base,
	const gchar  *reference
);

gchar *
lrs_url_get_query_param(
	const gchar  *url,
	const gchar  *name
);

gchar *
lrs_url_unwrap_known(
	const gchar  *url
);

gboolean
lrs_url_host_matches(
	const gchar  *host,
	const gchar  *domain
);

gchar *
lrs_url_replace_host(
	const gchar  *url,
	const gchar  *new_host
);

gchar *
lrs_url_encode_component(
	const gchar  *text
);

G_END_DECLS

#endif /* LRS_URL_H */
