/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-template.h - "{name|filter}" string templates */

#ifndef LRS_TEMPLATE_H
#define LRS_TEMPLATE_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <glib.h>

G_BEGIN_DECLS

/**
 * LrsTemplateLookup:
 * @name: the placeholder name inside the braces, before any filter
 * @user_data: closure data
 *
 * Resolves one placeholder.
 *
 * Returns: (transfer full) (nullable): the value, %NULL for "no value"
 */
typedef gchar *(*LrsTemplateLookup)(const gchar  *name,
                                    gpointer      user_data);

gboolean
lrs_template_validate(
	const gchar  *template_,
	GError      **error
);

gboolean
lrs_template_has_placeholders(
	const gchar  *template_
);

gchar *
lrs_template_render(
	const gchar        *template_,
	LrsTemplateLookup   lookup,
	gpointer            user_data,
	gboolean           *out_complete
);

gchar *
lrs_template_apply_filter(
	const gchar  *filter,
	const gchar  *value
);

G_END_DECLS

#endif /* LRS_TEMPLATE_H */
