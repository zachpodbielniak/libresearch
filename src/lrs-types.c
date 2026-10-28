/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-types.c - enumeration registration and string conversion */

#include "lrs-types.h"

G_DEFINE_ENUM_TYPE(LrsCategory, lrs_category,
	G_DEFINE_ENUM_VALUE(LRS_CATEGORY_WEB, "web"),
	G_DEFINE_ENUM_VALUE(LRS_CATEGORY_IMAGES, "images"),
	G_DEFINE_ENUM_VALUE(LRS_CATEGORY_VIDEOS, "videos"),
	G_DEFINE_ENUM_VALUE(LRS_CATEGORY_NEWS, "news"),
	G_DEFINE_ENUM_VALUE(LRS_CATEGORY_CODE, "code"))

G_DEFINE_ENUM_TYPE(LrsSafesearch, lrs_safesearch,
	G_DEFINE_ENUM_VALUE(LRS_SAFESEARCH_OFF, "off"),
	G_DEFINE_ENUM_VALUE(LRS_SAFESEARCH_MODERATE, "moderate"),
	G_DEFINE_ENUM_VALUE(LRS_SAFESEARCH_STRICT, "strict"))

G_DEFINE_ENUM_TYPE(LrsFetchArchive, lrs_fetch_archive,
	G_DEFINE_ENUM_VALUE(LRS_FETCH_ARCHIVE_NEVER, "never"),
	G_DEFINE_ENUM_VALUE(LRS_FETCH_ARCHIVE_FALLBACK, "fallback"),
	G_DEFINE_ENUM_VALUE(LRS_FETCH_ARCHIVE_ONLY, "only"))

G_DEFINE_ENUM_TYPE(LrsTimeRange, lrs_time_range,
	G_DEFINE_ENUM_VALUE(LRS_TIME_RANGE_ANY, "any"),
	G_DEFINE_ENUM_VALUE(LRS_TIME_RANGE_DAY, "day"),
	G_DEFINE_ENUM_VALUE(LRS_TIME_RANGE_WEEK, "week"),
	G_DEFINE_ENUM_VALUE(LRS_TIME_RANGE_MONTH, "month"),
	G_DEFINE_ENUM_VALUE(LRS_TIME_RANGE_YEAR, "year"))

G_DEFINE_ENUM_TYPE(LrsEngineState, lrs_engine_state,
	G_DEFINE_ENUM_VALUE(LRS_ENGINE_STATE_OK, "ok"),
	G_DEFINE_ENUM_VALUE(LRS_ENGINE_STATE_EMPTY, "empty"),
	G_DEFINE_ENUM_VALUE(LRS_ENGINE_STATE_BLOCKED, "blocked"),
	G_DEFINE_ENUM_VALUE(LRS_ENGINE_STATE_TIMEOUT, "timeout"),
	G_DEFINE_ENUM_VALUE(LRS_ENGINE_STATE_FETCH_ERROR, "fetch-error"),
	G_DEFINE_ENUM_VALUE(LRS_ENGINE_STATE_PARSE_MISMATCH, "parse-mismatch"),
	G_DEFINE_ENUM_VALUE(LRS_ENGINE_STATE_SUSPENDED, "suspended"),
	G_DEFINE_ENUM_VALUE(LRS_ENGINE_STATE_CANCELLED, "cancelled"))

G_DEFINE_ENUM_TYPE(LrsOutputFormat, lrs_output_format,
	G_DEFINE_ENUM_VALUE(LRS_OUTPUT_FORMAT_JSON, "json"),
	G_DEFINE_ENUM_VALUE(LRS_OUTPUT_FORMAT_JSONL, "jsonl"),
	G_DEFINE_ENUM_VALUE(LRS_OUTPUT_FORMAT_YAML, "yaml"),
	G_DEFINE_ENUM_VALUE(LRS_OUTPUT_FORMAT_CSV, "csv"),
	G_DEFINE_ENUM_VALUE(LRS_OUTPUT_FORMAT_RSS, "rss"),
	G_DEFINE_ENUM_VALUE(LRS_OUTPUT_FORMAT_PLAIN, "plain"))

/*
 * The registered nick is the canonical spelling everywhere: YAML config,
 * query parameters, JSON output and CLI flags all use it. The class is
 * kept alive by the type system after the first reference, so the
 * returned nick outlives the unref below.
 */
static const gchar *
enum_to_nick(
	GType  type,
	gint   value
){
	GEnumClass *klass;
	GEnumValue *ev;
	const gchar *nick;

	klass = (GEnumClass *)g_type_class_ref(type);
	ev = g_enum_get_value(klass, value);
	nick = (ev != NULL) ? ev->value_nick : NULL;
	g_type_class_unref(klass);
	return nick;
}

/* Parses a nick case-insensitively; FALSE leaves @out untouched. */
static gboolean
enum_from_nick(
	GType         type,
	const gchar  *text,
	gint         *out
){
	GEnumClass *klass;
	gboolean found;
	guint i;

	if (text == NULL)
		return FALSE;

	klass = (GEnumClass *)g_type_class_ref(type);
	found = FALSE;
	for (i = 0; i < klass->n_values; i++) {
		if (g_ascii_strcasecmp(klass->values[i].value_nick, text) == 0) {
			*out = klass->values[i].value;
			found = TRUE;
			break;
		}
	}
	g_type_class_unref(klass);
	return found;
}

/**
 * lrs_category_to_string:
 * @category: a #LrsCategory
 *
 * Returns: (transfer none): the canonical name, e.g. "web"
 */
const gchar *
lrs_category_to_string(
	LrsCategory  category
){
	return enum_to_nick(LRS_TYPE_CATEGORY, (gint)category);
}

/**
 * lrs_category_from_string:
 * @text: (nullable): a category name
 * @out_category: (out): the parsed category
 *
 * Accepts the canonical names plus "general" and "it" as aliases.
 *
 * Returns: %TRUE if @text named a category
 */
gboolean
lrs_category_from_string(
	const gchar  *text,
	LrsCategory  *out_category
){
	gint value;

	if (text != NULL && (g_ascii_strcasecmp(text, "general") == 0 ||
	                     g_ascii_strcasecmp(text, "all") == 0)) {
		*out_category = LRS_CATEGORY_WEB;
		return TRUE;
	}
	if (text != NULL && g_ascii_strcasecmp(text, "it") == 0) {
		*out_category = LRS_CATEGORY_CODE;
		return TRUE;
	}
	if (text != NULL && (g_ascii_strcasecmp(text, "image") == 0 ||
	                     g_ascii_strcasecmp(text, "video") == 0)) {
		*out_category = (text[0] == 'i' || text[0] == 'I') ?
			LRS_CATEGORY_IMAGES : LRS_CATEGORY_VIDEOS;
		return TRUE;
	}
	if (!enum_from_nick(LRS_TYPE_CATEGORY, text, &value))
		return FALSE;
	*out_category = (LrsCategory)value;
	return TRUE;
}

/**
 * lrs_safesearch_to_string:
 * @level: a #LrsSafesearch
 *
 * Returns: (transfer none): the canonical name
 */
const gchar *
lrs_safesearch_to_string(
	LrsSafesearch  level
){
	return enum_to_nick(LRS_TYPE_SAFESEARCH, (gint)level);
}

/**
 * lrs_safesearch_from_string:
 * @text: (nullable): "off", "moderate", "strict" or "0".."2"
 * @out_level: (out): the parsed level
 *
 * Returns: %TRUE if @text named a level
 */
gboolean
lrs_safesearch_from_string(
	const gchar    *text,
	LrsSafesearch  *out_level
){
	gint value;

	if (text != NULL && text[0] >= '0' && text[0] <= '2' && text[1] == '\0') {
		*out_level = (LrsSafesearch)(text[0] - '0');
		return TRUE;
	}
	if (!enum_from_nick(LRS_TYPE_SAFESEARCH, text, &value))
		return FALSE;
	*out_level = (LrsSafesearch)value;
	return TRUE;
}

/**
 * lrs_fetch_archive_to_string:
 * @mode: a #LrsFetchArchive
 *
 * Returns: (transfer none): the canonical name
 */
const gchar *
lrs_fetch_archive_to_string(
	LrsFetchArchive  mode
){
	return enum_to_nick(LRS_TYPE_FETCH_ARCHIVE, (gint)mode);
}

/**
 * lrs_fetch_archive_from_string:
 * @text: (nullable): "never", "fallback" or "only"; "1"/"true"/"yes" mean
 *   fallback and "0"/"false"/"no" mean never
 * @out_mode: (out): the parsed mode
 *
 * Returns: %TRUE if @text named a mode
 */
gboolean
lrs_fetch_archive_from_string(
	const gchar      *text,
	LrsFetchArchive  *out_mode
){
	gint value;

	if (text != NULL && (g_strcmp0(text, "1") == 0 || g_ascii_strcasecmp(text, "true") == 0 ||
	                     g_ascii_strcasecmp(text, "yes") == 0)) {
		*out_mode = LRS_FETCH_ARCHIVE_FALLBACK;
		return TRUE;
	}
	if (text != NULL && (g_strcmp0(text, "0") == 0 || g_ascii_strcasecmp(text, "false") == 0 ||
	                     g_ascii_strcasecmp(text, "no") == 0)) {
		*out_mode = LRS_FETCH_ARCHIVE_NEVER;
		return TRUE;
	}
	if (!enum_from_nick(LRS_TYPE_FETCH_ARCHIVE, text, &value))
		return FALSE;
	*out_mode = (LrsFetchArchive)value;
	return TRUE;
}

/**
 * lrs_time_range_to_string:
 * @range: a #LrsTimeRange
 *
 * Returns: (transfer none): the canonical name
 */
const gchar *
lrs_time_range_to_string(
	LrsTimeRange  range
){
	return enum_to_nick(LRS_TYPE_TIME_RANGE, (gint)range);
}

/**
 * lrs_time_range_from_string:
 * @text: (nullable): a range name; "" and "all" mean any
 * @out_range: (out): the parsed range
 *
 * Returns: %TRUE if @text named a range
 */
gboolean
lrs_time_range_from_string(
	const gchar   *text,
	LrsTimeRange  *out_range
){
	gint value;

	if (text != NULL && (text[0] == '\0' || g_ascii_strcasecmp(text, "all") == 0)) {
		*out_range = LRS_TIME_RANGE_ANY;
		return TRUE;
	}
	if (!enum_from_nick(LRS_TYPE_TIME_RANGE, text, &value))
		return FALSE;
	*out_range = (LrsTimeRange)value;
	return TRUE;
}

/**
 * lrs_engine_state_to_string:
 * @state: a #LrsEngineState
 *
 * Returns: (transfer none): the canonical name, e.g. "parse-mismatch"
 */
const gchar *
lrs_engine_state_to_string(
	LrsEngineState  state
){
	return enum_to_nick(LRS_TYPE_ENGINE_STATE, (gint)state);
}

/**
 * lrs_engine_state_from_string:
 * @text: (nullable): a state name
 * @out_state: (out): the parsed state
 *
 * Returns: %TRUE if @text named a state
 */
gboolean
lrs_engine_state_from_string(
	const gchar     *text,
	LrsEngineState  *out_state
){
	gint value;

	if (!enum_from_nick(LRS_TYPE_ENGINE_STATE, text, &value))
		return FALSE;
	*out_state = (LrsEngineState)value;
	return TRUE;
}

/**
 * lrs_engine_state_is_failure:
 * @state: a #LrsEngineState
 *
 * OK and EMPTY are answers; SUSPENDED and CANCELLED are not attempts.
 * Everything else counts against the engine's health.
 *
 * Returns: %TRUE if @state represents a failed attempt
 */
gboolean
lrs_engine_state_is_failure(
	LrsEngineState  state
){
	switch (state) {
	case LRS_ENGINE_STATE_BLOCKED:
	case LRS_ENGINE_STATE_TIMEOUT:
	case LRS_ENGINE_STATE_FETCH_ERROR:
	case LRS_ENGINE_STATE_PARSE_MISMATCH:
		return TRUE;
	case LRS_ENGINE_STATE_OK:
	case LRS_ENGINE_STATE_EMPTY:
	case LRS_ENGINE_STATE_SUSPENDED:
	case LRS_ENGINE_STATE_CANCELLED:
	default:
		return FALSE;
	}
}

/**
 * lrs_output_format_to_string:
 * @format: a #LrsOutputFormat
 *
 * Returns: (transfer none): the canonical name
 */
const gchar *
lrs_output_format_to_string(
	LrsOutputFormat  format
){
	return enum_to_nick(LRS_TYPE_OUTPUT_FORMAT, (gint)format);
}

/**
 * lrs_output_format_from_string:
 * @text: (nullable): a format name; "text" is an alias for plain
 * @out_format: (out): the parsed format
 *
 * Returns: %TRUE if @text named a format
 */
gboolean
lrs_output_format_from_string(
	const gchar      *text,
	LrsOutputFormat  *out_format
){
	gint value;

	if (text != NULL && g_ascii_strcasecmp(text, "text") == 0) {
		*out_format = LRS_OUTPUT_FORMAT_PLAIN;
		return TRUE;
	}
	if (!enum_from_nick(LRS_TYPE_OUTPUT_FORMAT, text, &value))
		return FALSE;
	*out_format = (LrsOutputFormat)value;
	return TRUE;
}
