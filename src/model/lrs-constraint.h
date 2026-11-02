/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-constraint.h - a structured search condition: site, filetype, dates, ... */

#ifndef LRS_CONSTRAINT_H
#define LRS_CONSTRAINT_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <glib-object.h>
#include "lrs-types.h"

G_BEGIN_DECLS

/**
 * LrsConstraintKind:
 * @LRS_CONSTRAINT_SITE: the result's host is the domain or under it ("site:")
 * @LRS_CONSTRAINT_HOST: the result's host is exactly the value
 * @LRS_CONSTRAINT_FILETYPE: the URL's path ends in the extension ("filetype:")
 * @LRS_CONSTRAINT_INTITLE: the title contains the text ("intitle:")
 * @LRS_CONSTRAINT_INURL: the URL contains the text ("inurl:")
 * @LRS_CONSTRAINT_INTEXT: the title or snippet contains the text ("intext:")
 * @LRS_CONSTRAINT_PHRASE: the exact phrase appears ("\"...\"")
 * @LRS_CONSTRAINT_AFTER: published at or after the time ("after:")
 * @LRS_CONSTRAINT_BEFORE: published before the time ("before:")
 * @LRS_CONSTRAINT_QUALIFIER: an engine-specific field comparison, such as
 *   a code host's "stars:>100" (the field is a result extra)
 *
 * What a constraint asks of a result. Engines translate the kinds they
 * support into their own operators (see the "operators" block of an engine
 * definition); the search service checks the rest on the results.
 */
typedef enum
{
	LRS_CONSTRAINT_SITE = 0,
	LRS_CONSTRAINT_HOST,
	LRS_CONSTRAINT_FILETYPE,
	LRS_CONSTRAINT_INTITLE,
	LRS_CONSTRAINT_INURL,
	LRS_CONSTRAINT_INTEXT,
	LRS_CONSTRAINT_PHRASE,
	LRS_CONSTRAINT_AFTER,
	LRS_CONSTRAINT_BEFORE,
	LRS_CONSTRAINT_QUALIFIER
} LrsConstraintKind;

GType lrs_constraint_kind_get_type(void) G_GNUC_CONST;
#define LRS_TYPE_CONSTRAINT_KIND (lrs_constraint_kind_get_type())

GType lrs_constraint_get_type(void) G_GNUC_CONST;
#define LRS_TYPE_CONSTRAINT (lrs_constraint_get_type())

LrsConstraint *
lrs_constraint_new(
	LrsConstraintKind  kind,
	const gchar       *value
);

LrsConstraint *
lrs_constraint_new_time(
	LrsConstraintKind  kind,
	gint64             usec
);

LrsConstraint *
lrs_constraint_new_qualifier(
	const gchar  *field,
	const gchar  *op,
	const gchar  *value
);

LrsConstraint *
lrs_constraint_ref(
	LrsConstraint  *self
);

void
lrs_constraint_unref(
	LrsConstraint  *self
);

LrsConstraintKind
lrs_constraint_get_kind(
	const LrsConstraint  *self
);

const gchar *
lrs_constraint_get_value(
	const LrsConstraint  *self
);

gint64
lrs_constraint_get_time(
	const LrsConstraint  *self
);

const gchar *
lrs_constraint_get_field(
	const LrsConstraint  *self
);

const gchar *
lrs_constraint_get_op(
	const LrsConstraint  *self
);

void
lrs_constraint_set_negated(
	LrsConstraint  *self,
	gboolean        negated
);

gboolean
lrs_constraint_get_negated(
	const LrsConstraint  *self
);

void
lrs_constraint_set_group(
	LrsConstraint  *self,
	guint           group
);

guint
lrs_constraint_get_group(
	const LrsConstraint  *self
);

gboolean
lrs_constraint_matches(
	const LrsConstraint  *self,
	LrsResult            *result,
	gboolean             *out_known
);

gboolean
lrs_constraint_matches_fields(
	const LrsConstraint  *self,
	const gchar          *url,
	const gchar          *title,
	const gchar          *snippet,
	gint64                published,
	GHashTable           *extra,
	gboolean             *out_known
);

gchar *
lrs_constraint_to_string(
	const LrsConstraint  *self
);

const gchar *
lrs_constraint_kind_to_string(
	LrsConstraintKind  kind
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LrsConstraint, lrs_constraint_unref)

G_END_DECLS

#endif /* LRS_CONSTRAINT_H */
