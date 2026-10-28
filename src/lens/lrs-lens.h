/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-lens.h - per-domain block, boost and rewrite rules */

#ifndef LRS_LENS_H
#define LRS_LENS_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <glib-object.h>
#include <yaml-glib.h>
#include "lrs-types.h"

G_BEGIN_DECLS

#define LRS_TYPE_LENS (lrs_lens_get_type())
G_DECLARE_FINAL_TYPE(LrsLens, lrs_lens, LRS, LENS, GObject)

LrsLens *
lrs_lens_new(void);

LrsLens *
lrs_lens_copy(
	LrsLens  *self
);

gboolean
lrs_lens_load_mapping(
	LrsLens      *self,
	YamlMapping  *mapping,
	GError      **error
);

gboolean
lrs_lens_add_block(
	LrsLens      *self,
	const gchar  *domain
);

gboolean
lrs_lens_add_boost(
	LrsLens      *self,
	const gchar  *domain,
	gdouble       factor
);

gboolean
lrs_lens_add_rewrite(
	LrsLens      *self,
	const gchar  *domain,
	const gchar  *replacement
);

gboolean
lrs_lens_is_blocked(
	LrsLens      *self,
	const gchar  *url
);

gdouble
lrs_lens_get_boost(
	LrsLens      *self,
	const gchar  *url
);

gchar *
lrs_lens_rewrite_url(
	LrsLens      *self,
	const gchar  *url
);

guint
lrs_lens_apply(
	LrsLens    *self,
	GPtrArray  *results
);

GStrv
lrs_lens_get_blocked(
	LrsLens  *self
);

gboolean
lrs_lens_is_empty(
	LrsLens  *self
);

gchar *
lrs_lens_normalize_domain(
	const gchar  *domain
);

G_END_DECLS

#endif /* LRS_LENS_H */
