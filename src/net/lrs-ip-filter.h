/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-ip-filter.h - address classification for the SSRF guard and proxies */

#ifndef LRS_IP_FILTER_H
#define LRS_IP_FILTER_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

gboolean
lrs_ip_is_public(
	GInetAddress  *address
);

gboolean
lrs_ip_string_is_public(
	const gchar  *address
);

gboolean
lrs_host_is_local(
	const gchar  *host
);

gboolean
lrs_ip_in_cidrs(
	GInetAddress         *address,
	const gchar * const  *cidrs
);

gchar *
lrs_ip_resolve_client(
	const gchar          *peer,
	const gchar          *forwarded_for,
	const gchar * const  *trusted_proxies
);

G_END_DECLS

#endif /* LRS_IP_FILTER_H */
