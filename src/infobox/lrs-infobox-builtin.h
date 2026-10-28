/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-infobox-builtin.h - the instant answers shipped with libresearch */

#ifndef LRS_INFOBOX_BUILTIN_H
#define LRS_INFOBOX_BUILTIN_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include "interfaces/lrs-interfaces.h"

G_BEGIN_DECLS

GPtrArray *
lrs_infobox_builtin_new_all(void);

gboolean
lrs_units_convert(
	gdouble       value,
	const gchar  *from,
	const gchar  *to,
	gdouble      *out_value,
	gchar       **out_from_name,
	gchar       **out_to_name,
	GError      **error
);

gboolean
lrs_colour_parse(
	const gchar  *text,
	guint8       *out_r,
	guint8       *out_g,
	guint8       *out_b
);

gboolean
lrs_conversion_parse(
	const gchar  *text,
	gdouble      *out_value,
	gchar       **out_from,
	gchar       **out_to
);

G_END_DECLS

#endif /* LRS_INFOBOX_BUILTIN_H */
