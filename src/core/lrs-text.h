/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-text.h - plain-text cleanup shared by parsers and renderers */

#ifndef LRS_TEXT_H
#define LRS_TEXT_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <glib.h>

G_BEGIN_DECLS

gchar *
lrs_text_normalize_space(
	const gchar  *text
);

gchar *
lrs_text_decode_entities(
	const gchar  *text
);

gchar *
lrs_text_strip_html(
	const gchar  *text
);

gchar *
lrs_text_truncate(
	const gchar  *text,
	glong         max_chars
);

gchar *
lrs_text_escape_html(
	const gchar  *text
);

gchar *
lrs_random_token(
	guint  n_bytes
);

G_END_DECLS

#endif /* LRS_TEXT_H */
