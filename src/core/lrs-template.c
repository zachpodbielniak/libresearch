/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-template.c - "{name|filter}" string templates */

#include "lrs-error.h"
#include "core/lrs-template.h"
#include "core/lrs-text.h"

#include <string.h>

/*
 * Template syntax, used by engine URLs, field templates and bangs:
 *
 *   {name}                 the looked-up value
 *   {name|filter|filter}   the value passed through filters left to right
 *   {{ and }}              literal braces
 *
 * Filters:
 *   urlencode   percent-encode for a URL component
 *   underscore  spaces become underscores (Wikipedia titles)
 *   strip_html  remove tags and decode entities
 *   lower       lowercase
 *   trim        trim whitespace
 *   seconds     a number of seconds as H:MM:SS / M:SS
 *   date        a UNIX timestamp as YYYY-MM-DD
 *   label       a machine name as a label: "research_note" -> "Research note"
 *   quote       wraps text containing a space in double quotes (for operators)
 *   wildcard    "any", "all" and "*" (any case) become empty: an optional
 *               path part, such as GitHub trending's language
 */

static const gchar * const known_filters[] = {
	"urlencode", "underscore", "strip_html", "lower", "trim", "seconds", "date", "label", "quote", "wildcard", NULL
};

/**
 * lrs_template_apply_filter:
 * @filter: a filter name
 * @value: the input
 *
 * Returns: (transfer full) (nullable): the filtered value, %NULL for an
 *   unknown filter or an input the filter cannot convert
 */
gchar *
lrs_template_apply_filter(
	const gchar  *filter,
	const gchar  *value
){
	if (g_strcmp0(filter, "urlencode") == 0)
		return g_uri_escape_string(value, NULL, FALSE);
	if (g_strcmp0(filter, "wildcard") == 0) {
		g_autofree gchar *trimmed = g_strstrip(g_strdup(value));

		if (g_ascii_strcasecmp(trimmed, "any") == 0 || g_ascii_strcasecmp(trimmed, "all") == 0 ||
		    strcmp(trimmed, "*") == 0)
			return g_strdup("");
		return g_steal_pointer(&trimmed);
	}
	if (g_strcmp0(filter, "underscore") == 0) {
		gchar *out = g_strdup(value);

		g_strdelimit(out, " ", '_');
		return out;
	}
	if (g_strcmp0(filter, "strip_html") == 0)
		return lrs_text_strip_html(value);
	if (g_strcmp0(filter, "lower") == 0)
		return g_utf8_strdown(value, -1);
	if (g_strcmp0(filter, "trim") == 0)
		return g_strstrip(g_strdup(value));
	if (g_strcmp0(filter, "seconds") == 0) {
		guint64 total;
		gdouble d;
		gchar *end;

		d = g_ascii_strtod(value, &end);
		if (end == value || d < 0)
			return NULL;
		total = (guint64)d;
		if (total >= 3600)
			return g_strdup_printf("%" G_GUINT64_FORMAT ":%02u:%02u", total / 3600,
			                       (guint)((total / 60) % 60), (guint)(total % 60));
		return g_strdup_printf("%u:%02u", (guint)(total / 60), (guint)(total % 60));
	}
	if (g_strcmp0(filter, "quote") == 0) {
		/* "two words" for operators that need quotes around spaces */
		if (strchr(value, ' ') != NULL)
			return g_strdup_printf("\"%s\"", value);
		return g_strdup(value);
	}
	if (g_strcmp0(filter, "label") == 0) {
		gchar *out = g_strdup(value);

		/* underscores to spaces, the first letter capitalised */
		g_strdelimit(out, "_", ' ');
		out[0] = g_ascii_toupper(out[0]);
		return out;
	}
	if (g_strcmp0(filter, "date") == 0) {
		g_autoptr(GDateTime) dt = NULL;
		gint64 ts;
		gchar *end;

		ts = g_ascii_strtoll(value, &end, 10);
		if (end == value)
			return NULL;
		if (ts > 100000000000LL) /* milliseconds */
			ts /= 1000;
		dt = g_date_time_new_from_unix_utc(ts);
		return dt != NULL ? g_date_time_format(dt, "%Y-%m-%d") : NULL;
	}
	return NULL;
}

/**
 * lrs_template_validate:
 * @template_: a template
 * @error: return location for a #GError
 *
 * Checks brace balance, non-empty placeholder names and filter names.
 *
 * Returns: %TRUE if @template_ is well formed
 */
gboolean
lrs_template_validate(
	const gchar  *template_,
	GError      **error
){
	const gchar *p;

	if (template_ == NULL)
		return TRUE;
	for (p = template_; *p != '\0'; p++) {
		const gchar *close;
		g_autofree gchar *inner = NULL;
		g_auto(GStrv) parts = NULL;
		guint i;

		if (*p == '{' && p[1] == '{') {
			p++;
			continue;
		}
		if (*p == '}' && p[1] == '}') {
			p++;
			continue;
		}
		if (*p == '}') {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "unbalanced '}' in template '%s'", template_);
			return FALSE;
		}
		if (*p != '{')
			continue;
		close = strchr(p, '}');
		if (close == NULL) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "unterminated '{' in template '%s'", template_);
			return FALSE;
		}
		inner = g_strndup(p + 1, (gsize)(close - p - 1));
		parts = g_strsplit(inner, "|", -1);
		if (parts[0] == NULL || g_strstrip(parts[0])[0] == '\0') {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "empty placeholder in template '%s'", template_);
			return FALSE;
		}
		for (i = 1; parts[i] != NULL; i++) {
			if (!g_strv_contains(known_filters, g_strstrip(parts[i]))) {
				g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
				            "unknown filter '%s' in template '%s'", parts[i], template_);
				return FALSE;
			}
		}
		p = close;
	}
	return TRUE;
}

/**
 * lrs_template_has_placeholders:
 * @template_: (nullable): a string
 *
 * Returns: %TRUE if @template_ contains at least one "{name}"
 */
gboolean
lrs_template_has_placeholders(
	const gchar  *template_
){
	const gchar *p;

	if (template_ == NULL)
		return FALSE;
	for (p = template_; *p != '\0'; p++) {
		if (*p == '{' && p[1] == '{') {
			p++;
			continue;
		}
		if (*p == '{' && strchr(p, '}') != NULL)
			return TRUE;
	}
	return FALSE;
}

/**
 * lrs_template_render:
 * @template_: a validated template
 * @lookup: (scope call): resolves placeholder names
 * @user_data: data for @lookup
 * @out_complete: (out) (optional): %FALSE if any placeholder had no value
 *
 * Returns: (transfer full): the rendered string; missing values render
 *   as empty
 */
gchar *
lrs_template_render(
	const gchar        *template_,
	LrsTemplateLookup   lookup,
	gpointer            user_data,
	gboolean           *out_complete
){
	GString *out;
	const gchar *p;
	gboolean complete;

	complete = TRUE;
	out = g_string_new(NULL);
	for (p = template_ != NULL ? template_ : ""; *p != '\0'; p++) {
		const gchar *close;
		g_autofree gchar *inner = NULL;
		g_auto(GStrv) parts = NULL;
		gchar *value;
		guint i;

		if ((*p == '{' && p[1] == '{') || (*p == '}' && p[1] == '}')) {
			g_string_append_c(out, *p);
			p++;
			continue;
		}
		if (*p != '{' || (close = strchr(p, '}')) == NULL) {
			g_string_append_c(out, *p);
			continue;
		}
		inner = g_strndup(p + 1, (gsize)(close - p - 1));
		parts = g_strsplit(inner, "|", -1);
		value = lookup(g_strstrip(parts[0]), user_data);
		for (i = 1; parts[i] != NULL && value != NULL; i++) {
			gchar *next = lrs_template_apply_filter(g_strstrip(parts[i]), value);

			g_free(value);
			value = next;
		}
		if (value == NULL || value[0] == '\0')
			complete = FALSE;
		if (value != NULL)
			g_string_append(out, value);
		g_free(value);
		p = close;
	}
	if (out_complete != NULL)
		*out_complete = complete;
	return g_string_free(out, FALSE);
}
