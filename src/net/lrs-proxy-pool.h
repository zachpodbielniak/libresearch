/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-proxy-pool.h - outbound proxy selection with failure accounting */

#ifndef LRS_PROXY_POOL_H
#define LRS_PROXY_POOL_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <glib-object.h>
#include "lrs-types.h"

G_BEGIN_DECLS

#define LRS_TYPE_PROXY_POOL (lrs_proxy_pool_get_type())
G_DECLARE_FINAL_TYPE(LrsProxyPool, lrs_proxy_pool, LRS, PROXY_POOL, GObject)

LrsProxyPool *
lrs_proxy_pool_new(
	guint     max_failures,
	gboolean  randomize_credentials
);

gboolean
lrs_proxy_pool_add(
	LrsProxyPool  *self,
	const gchar   *proxy,
	GError       **error
);

gboolean
lrs_proxy_pool_load_file(
	LrsProxyPool  *self,
	const gchar   *path,
	GError       **error
);

guint
lrs_proxy_pool_get_size(
	LrsProxyPool  *self
);

gchar *
lrs_proxy_pool_pick(
	LrsProxyPool  *self,
	const gchar   *avoid
);

void
lrs_proxy_pool_record_failure(
	LrsProxyPool  *self,
	const gchar   *proxy
);

void
lrs_proxy_pool_record_success(
	LrsProxyPool  *self,
	const gchar   *proxy
);

guint
lrs_proxy_pool_get_failures(
	LrsProxyPool  *self,
	const gchar   *proxy
);

gboolean
lrs_proxy_pool_get_randomize(
	LrsProxyPool  *self
);

gchar *
lrs_proxy_pool_normalize(
	const gchar  *proxy,
	GError      **error
);

G_END_DECLS

#endif /* LRS_PROXY_POOL_H */
