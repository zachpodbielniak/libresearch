/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-bang-table.h - "!w query" shortcuts */

#ifndef LRS_BANG_TABLE_H
#define LRS_BANG_TABLE_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <glib-object.h>
#include <yaml-glib.h>
#include "lrs-types.h"

G_BEGIN_DECLS

/**
 * LrsBang:
 * @trigger: the word after "!", lowercase, e.g. "w"
 * @name: display name
 * @url: (nullable): redirect template using {query}; %NULL for a bang that
 *   selects engines or a category instead
 * @category: the category to search, or -1 to keep the query's
 * @engines: (nullable) (array zero-terminated=1): engines to restrict to
 *
 * One bang. A bang either redirects to another site or reshapes the
 * search (category and/or engine restriction).
 */
typedef struct
{
	gchar   *trigger;
	gchar   *name;
	gchar   *url;
	gint     category;
	gchar  **engines;
} LrsBang;

GType lrs_bang_get_type(void) G_GNUC_CONST;
#define LRS_TYPE_BANG (lrs_bang_get_type())

LrsBang *
lrs_bang_copy(
	const LrsBang  *self
);

void
lrs_bang_free(
	LrsBang  *self
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LrsBang, lrs_bang_free)

#define LRS_TYPE_BANG_TABLE (lrs_bang_table_get_type())
G_DECLARE_FINAL_TYPE(LrsBangTable, lrs_bang_table, LRS, BANG_TABLE, GObject)

LrsBangTable *
lrs_bang_table_new(void);

gboolean
lrs_bang_table_load_sequence(
	LrsBangTable  *self,
	YamlSequence  *bangs,
	const gchar   *source,
	GError       **error
);

gboolean
lrs_bang_table_load_data(
	LrsBangTable  *self,
	const gchar   *yaml,
	gssize         length,
	const gchar   *source,
	GError       **error
);

const LrsBang *
lrs_bang_table_lookup(
	LrsBangTable  *self,
	const gchar   *trigger
);

GPtrArray *
lrs_bang_table_list(
	LrsBangTable  *self
);

const LrsBang *
lrs_bang_table_extract(
	LrsBangTable  *self,
	const gchar   *text,
	gchar        **out_remaining,
	gboolean      *out_lucky
);

gchar *
lrs_bang_build_url(
	const LrsBang  *bang,
	const gchar    *query
);

G_END_DECLS

#endif /* LRS_BANG_TABLE_H */
