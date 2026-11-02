/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-constraint.c - a structured search condition: site, filetype, dates, ... */

#include "lrs-error.h"
#include "model/lrs-model.h"
#include "model/lrs-constraint.h"
#include "core/lrs-url.h"

#include <math.h>
#include <string.h>

/*
 * A constraint is one condition a query puts on its results, in a form an
 * engine can translate into its own operators: the LQL search source turns
 * "filter site("docs.gtk.org") and published > now() - 7d" into a SITE and
 * an AFTER constraint on the LrsQuery. Each engine that supports a kind
 * sends it natively; for the others, the search service checks the
 * results with lrs_constraint_matches(), so every engine honours every
 * constraint.
 *
 * Constraints with the same non-zero group are alternatives (OR); every
 * group, and every ungrouped constraint, must hold (AND). A negated
 * constraint must not hold.
 */

struct _LrsConstraint
{
	gint                ref_count;
	LrsConstraintKind   kind;
	gchar              *value;    /* text, domain, extension; ISO date for times */
	gint64              usec;     /* AFTER, BEFORE */
	gchar              *field;    /* QUALIFIER */
	gchar              *op;       /* QUALIFIER: "=", ">", ">=", "<", "<=" */
	gboolean            negated;
	guint               group;
};

G_DEFINE_BOXED_TYPE(LrsConstraint, lrs_constraint, lrs_constraint_ref, lrs_constraint_unref)

static const GEnumValue kind_values[] = {
	{ LRS_CONSTRAINT_SITE, "LRS_CONSTRAINT_SITE", "site" },
	{ LRS_CONSTRAINT_HOST, "LRS_CONSTRAINT_HOST", "host" },
	{ LRS_CONSTRAINT_FILETYPE, "LRS_CONSTRAINT_FILETYPE", "filetype" },
	{ LRS_CONSTRAINT_INTITLE, "LRS_CONSTRAINT_INTITLE", "intitle" },
	{ LRS_CONSTRAINT_INURL, "LRS_CONSTRAINT_INURL", "inurl" },
	{ LRS_CONSTRAINT_INTEXT, "LRS_CONSTRAINT_INTEXT", "intext" },
	{ LRS_CONSTRAINT_PHRASE, "LRS_CONSTRAINT_PHRASE", "phrase" },
	{ LRS_CONSTRAINT_AFTER, "LRS_CONSTRAINT_AFTER", "after" },
	{ LRS_CONSTRAINT_BEFORE, "LRS_CONSTRAINT_BEFORE", "before" },
	{ LRS_CONSTRAINT_QUALIFIER, "LRS_CONSTRAINT_QUALIFIER", "qualifier" },
	{ 0, NULL, NULL }
};

GType
lrs_constraint_kind_get_type(void)
{
	static gsize type_id = 0;

	if (g_once_init_enter(&type_id)) {
		GType id = g_enum_register_static(g_intern_static_string("LrsConstraintKind"), kind_values);

		g_once_init_leave(&type_id, id);
	}
	return (GType)type_id;
}

/**
 * lrs_constraint_kind_to_string:
 * @kind: a kind
 *
 * Returns: (transfer none): its name ("site", "filetype", ...), which is
 *   also the key of its template in an engine's "operators" block
 */
const gchar *
lrs_constraint_kind_to_string(
	LrsConstraintKind  kind
){
	if ((guint)kind > LRS_CONSTRAINT_QUALIFIER)
		return "unknown";
	return kind_values[kind].value_nick;
}

static LrsConstraint *
constraint_alloc(
	LrsConstraintKind  kind
){
	LrsConstraint *self = g_slice_new0(LrsConstraint);

	self->ref_count = 1;
	self->kind = kind;
	return self;
}

/**
 * lrs_constraint_new:
 * @kind: a text kind (site, host, filetype, intitle, inurl, intext, phrase)
 * @value: the domain, extension or text
 *
 * Domains and extensions are lower-cased; a leading "www." on a domain and
 * a leading "." on an extension are dropped.
 *
 * Returns: (transfer full): the constraint
 */
LrsConstraint *
lrs_constraint_new(
	LrsConstraintKind  kind,
	const gchar       *value
){
	LrsConstraint *self;

	g_return_val_if_fail(value != NULL, NULL);
	self = constraint_alloc(kind);
	switch (kind) {
	case LRS_CONSTRAINT_SITE:
	case LRS_CONSTRAINT_HOST: {
		gchar *lower = g_ascii_strdown(value, -1);

		self->value = g_str_has_prefix(lower, "www.") ? g_strdup(lower + 4) : g_strdup(lower);
		g_free(lower);
		break;
	}
	case LRS_CONSTRAINT_FILETYPE:
		self->value = g_ascii_strdown(value[0] == '.' ? value + 1 : value, -1);
		break;
	default:
		self->value = g_strdup(value);
		break;
	}
	return self;
}

/**
 * lrs_constraint_new_time:
 * @kind: %LRS_CONSTRAINT_AFTER or %LRS_CONSTRAINT_BEFORE
 * @usec: the moment, microseconds since the epoch (UTC)
 *
 * Returns: (transfer full): the constraint; its value is the date
 *   ("2026-10-25") engines' after:/before: operators take
 */
LrsConstraint *
lrs_constraint_new_time(
	LrsConstraintKind  kind,
	gint64             usec
){
	LrsConstraint *self = constraint_alloc(kind);
	g_autoptr(GDateTime) dt = g_date_time_new_from_unix_utc(usec / G_USEC_PER_SEC);

	self->usec = usec;
	self->value = dt != NULL ? g_date_time_format(dt, "%Y-%m-%d") : g_strdup("");
	return self;
}

/**
 * lrs_constraint_new_qualifier:
 * @field: the result extra it compares ("stars")
 * @op: "=", ">", ">=", "<" or "<="
 * @value: the value, as text
 *
 * Returns: (transfer full): the constraint
 */
LrsConstraint *
lrs_constraint_new_qualifier(
	const gchar  *field,
	const gchar  *op,
	const gchar  *value
){
	LrsConstraint *self;

	g_return_val_if_fail(field != NULL && op != NULL && value != NULL, NULL);
	self = constraint_alloc(LRS_CONSTRAINT_QUALIFIER);
	self->field = g_strdup(field);
	self->op = g_strdup(op);
	self->value = g_strdup(value);
	return self;
}

/**
 * lrs_constraint_ref:
 * @self: a constraint
 *
 * Returns: (transfer full): @self
 */
LrsConstraint *
lrs_constraint_ref(
	LrsConstraint  *self
){
	g_return_val_if_fail(self != NULL, NULL);
	g_atomic_int_inc(&self->ref_count);
	return self;
}

/**
 * lrs_constraint_unref:
 * @self: (transfer full): a constraint
 */
void
lrs_constraint_unref(
	LrsConstraint  *self
){
	if (self == NULL || !g_atomic_int_dec_and_test(&self->ref_count))
		return;
	g_free(self->value);
	g_free(self->field);
	g_free(self->op);
	g_slice_free(LrsConstraint, self);
}

/**
 * lrs_constraint_get_kind:
 * @self: a constraint
 *
 * Returns: the kind
 */
LrsConstraintKind
lrs_constraint_get_kind(
	const LrsConstraint  *self
){
	g_return_val_if_fail(self != NULL, LRS_CONSTRAINT_INTEXT);
	return self->kind;
}

/**
 * lrs_constraint_get_value:
 * @self: a constraint
 *
 * Returns: (transfer none): the value (a date "YYYY-MM-DD" for times)
 */
const gchar *
lrs_constraint_get_value(
	const LrsConstraint  *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->value;
}

/**
 * lrs_constraint_get_time:
 * @self: an AFTER or BEFORE constraint
 *
 * Returns: the moment in microseconds since the epoch
 */
gint64
lrs_constraint_get_time(
	const LrsConstraint  *self
){
	g_return_val_if_fail(self != NULL, 0);
	return self->usec;
}

/**
 * lrs_constraint_get_field:
 * @self: a qualifier constraint
 *
 * Returns: (transfer none) (nullable): the extra it compares
 */
const gchar *
lrs_constraint_get_field(
	const LrsConstraint  *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->field;
}

/**
 * lrs_constraint_get_op:
 * @self: a qualifier constraint
 *
 * Returns: (transfer none) (nullable): the comparison
 */
const gchar *
lrs_constraint_get_op(
	const LrsConstraint  *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->op;
}

/**
 * lrs_constraint_set_negated:
 * @self: a constraint
 * @negated: whether the condition must not hold
 */
void
lrs_constraint_set_negated(
	LrsConstraint  *self,
	gboolean        negated
){
	g_return_if_fail(self != NULL);
	self->negated = negated != FALSE;
}

/**
 * lrs_constraint_get_negated:
 * @self: a constraint
 *
 * Returns: %TRUE if the condition must not hold
 */
gboolean
lrs_constraint_get_negated(
	const LrsConstraint  *self
){
	g_return_val_if_fail(self != NULL, FALSE);
	return self->negated;
}

/**
 * lrs_constraint_set_group:
 * @self: a constraint
 * @group: an OR group id; 0 for none
 *
 * Constraints sharing a non-zero group are alternatives.
 */
void
lrs_constraint_set_group(
	LrsConstraint  *self,
	guint           group
){
	g_return_if_fail(self != NULL);
	self->group = group;
}

/**
 * lrs_constraint_get_group:
 * @self: a constraint
 *
 * Returns: the OR group id, 0 for none
 */
guint
lrs_constraint_get_group(
	const LrsConstraint  *self
){
	g_return_val_if_fail(self != NULL, 0);
	return self->group;
}

/* ------------------------------------------------------------------------ */
/* Matching                                                                 */
/* ------------------------------------------------------------------------ */

static gboolean
contains_folded(
	const gchar  *haystack,
	const gchar  *needle
){
	g_autofree gchar *h = NULL;
	g_autofree gchar *n = NULL;

	if (haystack == NULL || needle == NULL)
		return FALSE;
	h = g_utf8_casefold(haystack, -1);
	n = g_utf8_casefold(needle, -1);
	return strstr(h, n) != NULL;
}

static gboolean
extension_is(
	const gchar  *url,
	const gchar  *extension
){
	g_autoptr(GUri) uri = url != NULL ? g_uri_parse(url, G_URI_FLAGS_ENCODED | G_URI_FLAGS_PARSE_RELAXED, NULL) : NULL;
	const gchar *path;
	const gchar *slash;
	const gchar *dot;

	if (uri == NULL)
		return FALSE;
	path = g_uri_get_path(uri);
	slash = strrchr(path, '/');
	dot = strrchr(slash != NULL ? slash : path, '.');
	return dot != NULL && g_ascii_strcasecmp(dot + 1, extension) == 0;
}

static gboolean
compare_qualifier(
	const LrsConstraint  *self,
	const gchar          *actual,
	gboolean             *out_known
){
	gchar *end_a = NULL;
	gchar *end_v = NULL;
	gdouble a;
	gdouble v;

	if (actual == NULL) {
		*out_known = FALSE;
		return FALSE;
	}
	a = g_ascii_strtod(actual, &end_a);
	v = g_ascii_strtod(self->value, &end_v);
	/* numbers compare as numbers, anything else as case-folded text */
	if (end_a != actual && *end_a == '\0' && end_v != self->value && *end_v == '\0') {
		if (strcmp(self->op, ">") == 0)  return a > v;
		if (strcmp(self->op, ">=") == 0) return a >= v;
		if (strcmp(self->op, "<") == 0)  return a < v;
		if (strcmp(self->op, "<=") == 0) return a <= v;
		return a == v;
	}
	{
		g_autofree gchar *fa = g_utf8_casefold(actual, -1);
		g_autofree gchar *fv = g_utf8_casefold(self->value, -1);
		gint c = strcmp(fa, fv);

		if (strcmp(self->op, ">") == 0)  return c > 0;
		if (strcmp(self->op, ">=") == 0) return c >= 0;
		if (strcmp(self->op, "<") == 0)  return c < 0;
		if (strcmp(self->op, "<=") == 0) return c <= 0;
		return c == 0;
	}
}

/**
 * lrs_constraint_matches_fields:
 * @self: a constraint
 * @url: (nullable): the result's URL
 * @title: (nullable): its title
 * @snippet: (nullable): its snippet
 * @published: its publication time in microseconds, or G_MININT64 when
 *   unknown
 * @extra: (nullable) (element-type utf8 utf8): its extras
 * @out_known: (out) (optional): %FALSE when the fields cannot decide (a
 *   date constraint on a result without a date, a qualifier on a result
 *   without that extra)
 *
 * Checks the constraint (negation included) against a result's fields.
 * Text matching is case-insensitive.
 *
 * Returns: %TRUE if the result satisfies the constraint
 */
gboolean
lrs_constraint_matches_fields(
	const LrsConstraint  *self,
	const gchar          *url,
	const gchar          *title,
	const gchar          *snippet,
	gint64                published,
	GHashTable           *extra,
	gboolean             *out_known
){
	gboolean known = TRUE;
	gboolean match = FALSE;

	g_return_val_if_fail(self != NULL, FALSE);
	switch (self->kind) {
	case LRS_CONSTRAINT_SITE:
	case LRS_CONSTRAINT_HOST: {
		g_autofree gchar *host = lrs_url_get_host(url);

		/* HOST is the exact host, as LQL's host column shows it; SITE is
		 * the domain or any host below it */
		match = host != NULL && (self->kind == LRS_CONSTRAINT_HOST
		                         ? g_ascii_strcasecmp(host, self->value) == 0
		                         : lrs_url_host_matches(host, self->value));
		break;
	}
	case LRS_CONSTRAINT_FILETYPE:
		match = extension_is(url, self->value);
		break;
	case LRS_CONSTRAINT_INTITLE:
		match = contains_folded(title, self->value);
		break;
	case LRS_CONSTRAINT_INURL:
		match = contains_folded(url, self->value);
		break;
	case LRS_CONSTRAINT_INTEXT:
	case LRS_CONSTRAINT_PHRASE:
		match = contains_folded(title, self->value) || contains_folded(snippet, self->value);
		break;
	case LRS_CONSTRAINT_AFTER:
	case LRS_CONSTRAINT_BEFORE:
		if (published == G_MININT64)
			known = FALSE;
		else
			match = self->kind == LRS_CONSTRAINT_AFTER ? published >= self->usec : published < self->usec;
		break;
	case LRS_CONSTRAINT_QUALIFIER:
		match = compare_qualifier(self, extra != NULL ? g_hash_table_lookup(extra, self->field) : NULL, &known);
		break;
	default:
		break;
	}
	if (out_known != NULL)
		*out_known = known;
	if (!known)
		return FALSE;
	return self->negated ? !match : match;
}

/**
 * lrs_constraint_matches:
 * @self: a constraint
 * @result: a result
 * @out_known: (out) (optional): %FALSE when the result cannot decide
 *
 * lrs_constraint_matches_fields() over a result.
 *
 * Returns: %TRUE if @result satisfies the constraint
 */
gboolean
lrs_constraint_matches(
	const LrsConstraint  *self,
	LrsResult            *result,
	gboolean             *out_known
){
	gint64 published = G_MININT64;

	g_return_val_if_fail(result != NULL, FALSE);
	if (!lrs_result_get_published_time(result, &published))
		published = G_MININT64;
	return lrs_constraint_matches_fields(self, result->url, result->title, result->snippet, published,
	                                     result->extra, out_known);
}

/**
 * lrs_constraint_to_string:
 * @self: a constraint
 *
 * Returns: (transfer full): a readable form for explain output:
 *   "site:docs.gtk.org", "-intitle:beta", "after:2026-10-25", "stars>100"
 */
gchar *
lrs_constraint_to_string(
	const LrsConstraint  *self
){
	g_return_val_if_fail(self != NULL, NULL);
	if (self->kind == LRS_CONSTRAINT_QUALIFIER)
		return g_strdup_printf("%s%s%s%s", self->negated ? "-" : "", self->field,
		                       strcmp(self->op, "=") == 0 ? ":" : self->op, self->value);
	if (self->kind == LRS_CONSTRAINT_PHRASE)
		return g_strdup_printf("%s\"%s\"", self->negated ? "-" : "", self->value);
	return g_strdup_printf("%s%s:%s", self->negated ? "-" : "", lrs_constraint_kind_to_string(self->kind),
	                       self->value);
}
