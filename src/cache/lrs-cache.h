/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-cache.h - two-level (memory LRU + disk) response cache */

#ifndef LRS_CACHE_H
#define LRS_CACHE_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <glib-object.h>
#include "lrs-types.h"

G_BEGIN_DECLS

#define LRS_TYPE_CACHE (lrs_cache_get_type())
G_DECLARE_FINAL_TYPE(LrsCache, lrs_cache, LRS, CACHE, GObject)

LrsCache *
lrs_cache_new(
	const gchar  *directory,
	guint         memory_entries,
	guint64       max_disk_bytes
);

GBytes *
lrs_cache_lookup(
	LrsCache     *self,
	const gchar  *namespace_,
	const gchar  *key,
	gint64        ttl_seconds,
	gchar       **out_content_type
);

gboolean
lrs_cache_store(
	LrsCache     *self,
	const gchar  *namespace_,
	const gchar  *key,
	GBytes       *data,
	const gchar  *content_type,
	GError      **error
);

void
lrs_cache_invalidate(
	LrsCache     *self,
	const gchar  *namespace_,
	const gchar  *key
);

guint
lrs_cache_sweep(
	LrsCache  *self,
	gint64     max_age_seconds
);

const gchar *
lrs_cache_get_directory(
	LrsCache  *self
);

gchar *
lrs_cache_hash_key(
	const gchar  *namespace_,
	const gchar  *key
);

G_END_DECLS

#endif /* LRS_CACHE_H */
