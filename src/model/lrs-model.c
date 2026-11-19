/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-model.c - the boxed value types every surface shares */

#include "lrs-error.h"
#include "model/lrs-model.h"
#include "model/lrs-constraint.h"

#include <stdio.h>
#include <string.h>

G_DEFINE_BOXED_TYPE(LrsQuery, lrs_query, lrs_query_ref, lrs_query_unref)
G_DEFINE_BOXED_TYPE(LrsResult, lrs_result, lrs_result_ref, lrs_result_unref)
G_DEFINE_BOXED_TYPE(LrsInfobox, lrs_infobox, lrs_infobox_ref, lrs_infobox_unref)
G_DEFINE_BOXED_TYPE(LrsEngineStatus, lrs_engine_status, lrs_engine_status_ref,
                    lrs_engine_status_unref)
G_DEFINE_BOXED_TYPE(LrsSearchResponse, lrs_search_response, lrs_search_response_ref,
                    lrs_search_response_unref)

/* ------------------------------------------------------------------------ */
/* LrsQuery                                                                 */
/* ------------------------------------------------------------------------ */

/**
 * lrs_query_new:
 * @text: (nullable): the query text
 *
 * Creates a web-category, page 1 query with infoboxes enabled.
 *
 * Returns: (transfer full): a new #LrsQuery
 */
LrsQuery *
lrs_query_new(
	const gchar  *text
){
	LrsQuery *self;

	self = g_new0(LrsQuery, 1);
	self->ref_count = 1;
	self->text = g_strdup(text != NULL ? text : "");
	self->category = LRS_CATEGORY_WEB;
	self->page = 1;
	self->safesearch = LRS_SAFESEARCH_MODERATE;
	self->time_range = LRS_TIME_RANGE_ANY;
	self->infoboxes = TRUE;
	return self;
}

/**
 * lrs_query_ref:
 * @self: a #LrsQuery
 *
 * Returns: (transfer full): @self with an extra reference
 */
LrsQuery *
lrs_query_ref(
	LrsQuery  *self
){
	g_return_val_if_fail(self != NULL, NULL);
	g_atomic_int_inc(&self->ref_count);
	return self;
}

/**
 * lrs_query_unref:
 * @self: (transfer full): a #LrsQuery
 *
 * Drops a reference, freeing the query when it was the last.
 */
void
lrs_query_unref(
	LrsQuery  *self
){
	if (self == NULL)
		return;
	if (!g_atomic_int_dec_and_test(&self->ref_count))
		return;
	g_free(self->text);
	g_free(self->language);
	g_strfreev(self->engines);
	g_strfreev(self->disabled_engines);
	if (self->constraints != NULL)
		g_ptr_array_unref(self->constraints);
	g_free(self);
}

/**
 * lrs_query_copy:
 * @self: a #LrsQuery
 *
 * Deep-copies @self; the copy has its own reference count.
 *
 * Returns: (transfer full): the copy
 */
LrsQuery *
lrs_query_copy(
	const LrsQuery  *self
){
	LrsQuery *copy;

	g_return_val_if_fail(self != NULL, NULL);

	copy = lrs_query_new(self->text);
	copy->category = self->category;
	copy->page = self->page;
	copy->limit = self->limit;
	copy->language = g_strdup(self->language);
	copy->safesearch = self->safesearch;
	copy->time_range = self->time_range;
	copy->engines = g_strdupv(self->engines);
	copy->disabled_engines = g_strdupv(self->disabled_engines);
	copy->no_cache = self->no_cache;
	copy->infoboxes = self->infoboxes;
	copy->confidential = self->confidential;
	if (self->constraints != NULL) {
		guint i;

		for (i = 0; i < self->constraints->len; i++)
			lrs_query_add_constraint(copy, g_ptr_array_index(self->constraints, i));
	}
	return copy;
}

/**
 * lrs_query_add_constraint:
 * @self: a #LrsQuery
 * @constraint: the constraint; it is referenced
 *
 * Adds a structured condition: engines that support its kind send it as
 * their own operator, and the search service checks it on the results of
 * the others.
 */
void
lrs_query_add_constraint(
	LrsQuery       *self,
	LrsConstraint  *constraint
){
	g_return_if_fail(self != NULL);
	g_return_if_fail(constraint != NULL);
	if (self->constraints == NULL)
		self->constraints = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_constraint_unref);
	g_ptr_array_add(self->constraints, lrs_constraint_ref(constraint));
}

/*
 * Splits query text into whitespace-separated tokens; a double quote
 * opens a span in which whitespace does not split, so "a b" and
 * intitle:"a b" each stay one token.
 */
static GPtrArray *
split_operator_tokens(
	const gchar  *text
){
	GPtrArray *tokens = g_ptr_array_new_with_free_func(g_free);
	const gchar *p = text;

	while (*p != '\0') {
		const gchar *start;
		gboolean quoted = FALSE;

		while (*p != '\0' && g_ascii_isspace(*p))
			p++;
		if (*p == '\0')
			break;
		start = p;
		while (*p != '\0' && (quoted || !g_ascii_isspace(*p))) {
			if (*p == '"')
				quoted = !quoted;
			p++;
		}
		g_ptr_array_add(tokens, g_strndup(start, (gsize)(p - start)));
	}
	return tokens;
}

/*
 * Turns one "key:value" token into a constraint, or returns NULL when it
 * is ordinary text: an unknown key, an empty value, a stray quote, a
 * site: with a path (a constraint is a host, so "site:github.com/x" is
 * left to the engines) or an after:/before: that is not YYYY-MM-DD.
 */
static LrsConstraint *
operator_token_constraint(
	const gchar  *token
){
	static const struct { const gchar *key; LrsConstraintKind kind; } keys[] = {
		{ "site", LRS_CONSTRAINT_SITE },
		{ "filetype", LRS_CONSTRAINT_FILETYPE },
		{ "ext", LRS_CONSTRAINT_FILETYPE },
		{ "intitle", LRS_CONSTRAINT_INTITLE },
		{ "inurl", LRS_CONSTRAINT_INURL },
		{ "intext", LRS_CONSTRAINT_INTEXT },
		{ "inbody", LRS_CONSTRAINT_INTEXT },
		{ "after", LRS_CONSTRAINT_AFTER },
		{ "before", LRS_CONSTRAINT_BEFORE }
	};
	g_autofree gchar *key = NULL;
	g_autofree gchar *value = NULL;
	const gchar *colon;
	LrsConstraint *constraint;
	gboolean negated;
	gsize len;
	guint i;

	/* "-key:value" negates; a quoted token is a phrase, not an operator */
	negated = token[0] == '-';
	if (negated)
		token++;
	colon = strchr(token, ':');
	if (token[0] == '"' || colon == NULL || colon == token)
		return NULL;
	key = g_ascii_strdown(token, (gssize)(colon - token));

	/* the value, with one pair of surrounding quotes removed */
	value = g_strdup(colon + 1);
	len = strlen(value);
	if (len >= 2 && value[0] == '"' && value[len - 1] == '"') {
		memmove(value, value + 1, len - 2);
		value[len - 2] = '\0';
	}
	if (value[0] == '\0' || strchr(value, '"') != NULL)
		return NULL;

	for (i = 0; i < G_N_ELEMENTS(keys); i++) {
		if (strcmp(key, keys[i].key) == 0)
			break;
	}
	if (i == G_N_ELEMENTS(keys))
		return NULL;

	switch (keys[i].kind) {
	case LRS_CONSTRAINT_SITE:
		if (strpbrk(value, "/:?#") != NULL || strchr(value, '.') == NULL)
			return NULL;
		constraint = lrs_constraint_new(LRS_CONSTRAINT_SITE, value);
		break;
	case LRS_CONSTRAINT_AFTER:
	case LRS_CONSTRAINT_BEFORE: {
		g_autofree gchar *iso = NULL;
		g_autoptr(GDateTime) when = NULL;

		/* dates only, and an after:/before: range is never negated */
		if (negated || strlen(value) != 10)
			return NULL;
		iso = g_strdup_printf("%sT00:00:00Z", value);
		when = g_date_time_new_from_iso8601(iso, NULL);
		if (when == NULL)
			return NULL;
		constraint = lrs_constraint_new_time(keys[i].kind, g_date_time_to_unix_usec(when));
		break;
	}
	default:
		constraint = lrs_constraint_new(keys[i].kind, value);
		break;
	}
	lrs_constraint_set_negated(constraint, negated);
	return constraint;
}

/**
 * lrs_query_extract_operators:
 * @self: a #LrsQuery
 *
 * Moves search operators typed in the query text into constraints, so a
 * plain search behaves like the LQL predicates: "site:x.org", "-site:x.org",
 * "filetype:pdf" (or "ext:"), "intitle:", "inurl:", "intext:" (or
 * "inbody:"), each optionally negated with "-", plus "after:YYYY-MM-DD" and
 * "before:YYYY-MM-DD". Engines with a template for a kind receive it as
 * their own operator; the search service checks the rest on the results.
 *
 * Quoted phrases and every other word stay in the text. Nothing changes
 * when the text would be left empty (a search needs words), and tokens
 * past %LRS_QUERY_MAX_CONSTRAINTS stay in the text as typed.
 *
 * Returns: the number of operators moved into constraints
 */
guint
lrs_query_extract_operators(
	LrsQuery  *self
){
	g_autoptr(GPtrArray) tokens = NULL;
	g_autoptr(GPtrArray) found = NULL;
	g_autoptr(GString) rest = NULL;
	guint existing;
	guint i;

	g_return_val_if_fail(self != NULL, 0);
	if (self->text == NULL || strchr(self->text, ':') == NULL)
		return 0;

	/* sort the tokens into constraints and the words that remain */
	tokens = split_operator_tokens(self->text);
	found = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_constraint_unref);
	rest = g_string_new(NULL);
	existing = self->constraints != NULL ? self->constraints->len : 0;
	for (i = 0; i < tokens->len; i++) {
		const gchar *token = g_ptr_array_index(tokens, i);
		LrsConstraint *constraint = NULL;

		if (existing + found->len < LRS_QUERY_MAX_CONSTRAINTS)
			constraint = operator_token_constraint(token);
		if (constraint != NULL) {
			g_ptr_array_add(found, constraint);
			continue;
		}
		if (rest->len > 0)
			g_string_append_c(rest, ' ');
		g_string_append(rest, token);
	}

	/* only operators: leave the query as typed */
	if (found->len == 0 || rest->len == 0)
		return 0;
	lrs_query_set_text(self, rest->str);
	for (i = 0; i < found->len; i++)
		lrs_query_add_constraint(self, g_ptr_array_index(found, i));
	return found->len;
}

/**
 * lrs_query_set_text:
 * @self: a #LrsQuery
 * @text: (nullable): new query text
 *
 * Replaces the query text.
 */
void
lrs_query_set_text(
	LrsQuery     *self,
	const gchar  *text
){
	g_return_if_fail(self != NULL);
	g_free(self->text);
	self->text = g_strdup(text != NULL ? text : "");
}

/*
 * Copies an engine id list, dropping empty entries and duplicates so
 * "ddg,,ddg" from a query string behaves like "ddg". NULL or an all-empty
 * list becomes NULL, which means "no restriction".
 */
static gchar **
dup_engine_list(
	const gchar * const  *engines
){
	GPtrArray *out;
	guint i;
	guint j;
	gboolean seen;

	if (engines == NULL)
		return NULL;

	out = g_ptr_array_new();
	for (i = 0; engines[i] != NULL; i++) {
		g_autofree gchar *id = g_strstrip(g_strdup(engines[i]));

		if (id[0] == '\0')
			continue;
		seen = FALSE;
		for (j = 0; j < out->len; j++) {
			if (g_strcmp0(g_ptr_array_index(out, j), id) == 0) {
				seen = TRUE;
				break;
			}
		}
		if (!seen)
			g_ptr_array_add(out, g_steal_pointer(&id));
	}
	if (out->len == 0) {
		g_ptr_array_free(out, TRUE);
		return NULL;
	}
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(out, FALSE);
}

/**
 * lrs_query_set_engines:
 * @self: a #LrsQuery
 * @engines: (nullable) (array zero-terminated=1): engine ids, or %NULL for all
 *
 * Restricts the search to the listed engines.
 */
void
lrs_query_set_engines(
	LrsQuery            *self,
	const gchar * const *engines
){
	g_return_if_fail(self != NULL);
	g_strfreev(self->engines);
	self->engines = dup_engine_list(engines);
}

/**
 * lrs_query_set_disabled_engines:
 * @self: a #LrsQuery
 * @engines: (nullable) (array zero-terminated=1): engine ids to skip
 *
 * Excludes the listed engines (a user preference) from the search.
 */
void
lrs_query_set_disabled_engines(
	LrsQuery            *self,
	const gchar * const *engines
){
	g_return_if_fail(self != NULL);
	g_strfreev(self->disabled_engines);
	self->disabled_engines = dup_engine_list(engines);
}

/**
 * lrs_query_set_language:
 * @self: a #LrsQuery
 * @language: (nullable): a language tag, or %NULL for the default
 *
 * Sets the preferred result language.
 */
void
lrs_query_set_language(
	LrsQuery     *self,
	const gchar  *language
){
	g_return_if_fail(self != NULL);
	g_free(self->language);
	self->language = (language != NULL && language[0] != '\0') ?
		g_strdup(language) : NULL;
}

/**
 * lrs_query_validate:
 * @self: a #LrsQuery
 * @error: return location for a #GError
 *
 * Checks the bounds every entrypoint shares: non-empty valid UTF-8 text no
 * longer than %LRS_QUERY_MAX_LENGTH, a page within 1..%LRS_QUERY_MAX_PAGE,
 * and a limit of at most 100. Language tags may only contain letters,
 * digits, '-' and '_' because they are substituted into engine URLs.
 *
 * Returns: %TRUE if the query is acceptable
 */
gboolean
lrs_query_validate(
	const LrsQuery  *self,
	GError         **error
){
	g_autofree gchar *stripped = NULL;
	const gchar *p;

	g_return_val_if_fail(self != NULL, FALSE);

	if (self->text == NULL || !g_utf8_validate(self->text, -1, NULL)) {
		g_set_error_literal(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT,
		                    "query text is not valid UTF-8");
		return FALSE;
	}
	stripped = g_strstrip(g_strdup(self->text));
	if (stripped[0] == '\0') {
		g_set_error_literal(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT,
		                    "query text is empty");
		return FALSE;
	}
	if (strlen(self->text) > LRS_QUERY_MAX_LENGTH) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT,
		            "query text is longer than %d bytes", LRS_QUERY_MAX_LENGTH);
		return FALSE;
	}
	if (self->constraints != NULL && self->constraints->len > LRS_QUERY_MAX_CONSTRAINTS) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT,
		            "a query takes at most %d constraints", LRS_QUERY_MAX_CONSTRAINTS);
		return FALSE;
	}
	if (self->page < 1 || self->page > LRS_QUERY_MAX_PAGE) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT,
		            "page must be between 1 and %d", LRS_QUERY_MAX_PAGE);
		return FALSE;
	}
	if (self->limit > 100) {
		g_set_error_literal(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT,
		                    "limit must be at most 100");
		return FALSE;
	}
	if (self->language != NULL) {
		if (strlen(self->language) > 16) {
			g_set_error_literal(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT,
			                    "language tag is too long");
			return FALSE;
		}
		for (p = self->language; *p != '\0'; p++) {
			if (!g_ascii_isalnum(*p) && *p != '-' && *p != '_') {
				g_set_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT,
				            "invalid language tag '%s'", self->language);
				return FALSE;
			}
		}
	}
	return TRUE;
}

/**
 * lrs_query_wants_engine:
 * @self: a #LrsQuery
 * @engine_id: an engine id
 *
 * Applies the query's explicit engine list and its exclusions. An explicit
 * list wins over exclusions: naming an engine selects it even if the
 * user's preferences normally disable it.
 *
 * Returns: %TRUE if @engine_id should be queried
 */
gboolean
lrs_query_wants_engine(
	const LrsQuery  *self,
	const gchar     *engine_id
){
	g_return_val_if_fail(self != NULL, FALSE);

	if (self->engines != NULL)
		return g_strv_contains((const gchar * const *)self->engines, engine_id);
	if (self->disabled_engines != NULL &&
	    g_strv_contains((const gchar * const *)self->disabled_engines, engine_id))
		return FALSE;
	return TRUE;
}

/* ------------------------------------------------------------------------ */
/* LrsResult                                                                */
/* ------------------------------------------------------------------------ */

/**
 * lrs_result_new:
 * @url: the target URL
 * @title: (nullable): the title
 * @snippet: (nullable): the excerpt
 *
 * Returns: (transfer full): a new #LrsResult in the web category
 */
LrsResult *
lrs_result_new(
	const gchar  *url,
	const gchar  *title,
	const gchar  *snippet
){
	LrsResult *self;

	self = g_new0(LrsResult, 1);
	self->ref_count = 1;
	self->url = g_strdup(url != NULL ? url : "");
	self->title = g_strdup(title != NULL ? title : "");
	self->snippet = g_strdup(snippet);
	self->category = LRS_CATEGORY_WEB;
	self->relevance = -1.0;
	self->engines = g_ptr_array_new_with_free_func(g_free);
	self->extra = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	return self;
}

/**
 * lrs_result_ref:
 * @self: a #LrsResult
 *
 * Returns: (transfer full): @self with an extra reference
 */
LrsResult *
lrs_result_ref(
	LrsResult  *self
){
	g_return_val_if_fail(self != NULL, NULL);
	g_atomic_int_inc(&self->ref_count);
	return self;
}

/**
 * lrs_result_unref:
 * @self: (transfer full): a #LrsResult
 *
 * Drops a reference.
 */
void
lrs_result_unref(
	LrsResult  *self
){
	if (self == NULL)
		return;
	if (!g_atomic_int_dec_and_test(&self->ref_count))
		return;
	g_free(self->url);
	g_free(self->normalized_url);
	g_free(self->title);
	g_free(self->snippet);
	g_free(self->thumbnail);
	g_free(self->image);
	g_free(self->published);
	g_free(self->author);
	g_free(self->hidden_by);
	g_ptr_array_unref(self->engines);
	g_hash_table_unref(self->extra);
	g_free(self);
}

/**
 * lrs_result_copy:
 * @self: a #LrsResult
 *
 * Deep-copies @self, including its engine list and extras.
 *
 * Returns: (transfer full): the copy
 */
LrsResult *
lrs_result_copy(
	const LrsResult  *self
){
	LrsResult *copy;
	GHashTableIter iter;
	gpointer key;
	gpointer value;
	guint i;

	g_return_val_if_fail(self != NULL, NULL);

	copy = lrs_result_new(self->url, self->title, self->snippet);
	copy->normalized_url = g_strdup(self->normalized_url);
	copy->thumbnail = g_strdup(self->thumbnail);
	copy->image = g_strdup(self->image);
	copy->published = g_strdup(self->published);
	copy->author = g_strdup(self->author);
	copy->hidden_by = g_strdup(self->hidden_by);
	copy->category = self->category;
	copy->position = self->position;
	copy->score = self->score;
	copy->relevance = self->relevance;
	for (i = 0; i < self->engines->len; i++)
		g_ptr_array_add(copy->engines, g_strdup(g_ptr_array_index(self->engines, i)));
	g_hash_table_iter_init(&iter, self->extra);
	while (g_hash_table_iter_next(&iter, &key, &value))
		g_hash_table_insert(copy->extra, g_strdup(key), g_strdup(value));
	return copy;
}

/**
 * lrs_result_add_engine:
 * @self: a #LrsResult
 * @engine_id: an engine id
 *
 * Records that @engine_id returned this result; duplicates are ignored.
 */
void
lrs_result_add_engine(
	LrsResult    *self,
	const gchar  *engine_id
){
	g_return_if_fail(self != NULL);
	g_return_if_fail(engine_id != NULL);

	if (!lrs_result_has_engine(self, engine_id))
		g_ptr_array_add(self->engines, g_strdup(engine_id));
}

/**
 * lrs_result_has_engine:
 * @self: a #LrsResult
 * @engine_id: an engine id
 *
 * Returns: %TRUE if @engine_id returned this result
 */
gboolean
lrs_result_has_engine(
	const LrsResult  *self,
	const gchar      *engine_id
){
	guint i;

	g_return_val_if_fail(self != NULL, FALSE);

	for (i = 0; i < self->engines->len; i++) {
		if (g_strcmp0(g_ptr_array_index(self->engines, i), engine_id) == 0)
			return TRUE;
	}
	return FALSE;
}

/**
 * lrs_result_set_extra:
 * @self: a #LrsResult
 * @key: the fact name
 * @value: (nullable): the value; %NULL or "" removes the fact
 *
 * Sets an engine-specific fact such as "stars" or "duration".
 */
void
lrs_result_set_extra(
	LrsResult    *self,
	const gchar  *key,
	const gchar  *value
){
	g_return_if_fail(self != NULL);
	g_return_if_fail(key != NULL);

	if (value == NULL || value[0] == '\0') {
		g_hash_table_remove(self->extra, key);
		return;
	}
	g_hash_table_replace(self->extra, g_strdup(key), g_strdup(value));
}

/**
 * lrs_result_get_extra:
 * @self: a #LrsResult
 * @key: the fact name
 *
 * Returns: (transfer none) (nullable): the value, or %NULL
 */
const gchar *
lrs_result_get_extra(
	const LrsResult  *self,
	const gchar      *key
){
	g_return_val_if_fail(self != NULL, NULL);
	return g_hash_table_lookup(self->extra, key);
}

/**
 * lrs_result_hide:
 * @self: a #LrsResult
 * @by: (nullable): who hid it, as shown to the user (e.g. "Jev");
 *   %NULL shows it again
 *
 * Marks @self hidden. A result filter calls this rather than removing a
 * result, so the search can still disclose what was hidden and why: it
 * moves hidden results to #LrsSearchResponse.hidden. Later filters see
 * the result and should leave it alone.
 */
void
lrs_result_hide(
	LrsResult    *self,
	const gchar  *by
){
	g_return_if_fail(self != NULL);
	lrs_result_set_string(&self->hidden_by, by);
}

/**
 * lrs_result_set_string:
 * @field: (inout): pointer to a string field of a model struct
 * @value: (nullable): new value; "" is stored as %NULL
 *
 * Replaces an optional string field, normalizing empty to %NULL so every
 * serializer treats "no value" one way.
 */
void
lrs_result_set_string(
	gchar       **field,
	const gchar  *value
){
	g_free(*field);
	*field = (value != NULL && value[0] != '\0') ? g_strdup(value) : NULL;
}

/* ------------------------------------------------------------------------ */
/* LrsInfobox                                                               */
/* ------------------------------------------------------------------------ */

/**
 * lrs_infobox_new:
 * @provider: the provider id
 * @title: the heading
 *
 * Returns: (transfer full): a new #LrsInfobox
 */
LrsInfobox *
lrs_infobox_new(
	const gchar  *provider,
	const gchar  *title
){
	LrsInfobox *self;

	self = g_new0(LrsInfobox, 1);
	self->ref_count = 1;
	self->provider = g_strdup(provider != NULL ? provider : "");
	self->title = g_strdup(title != NULL ? title : "");
	self->fact_keys = g_ptr_array_new_with_free_func(g_free);
	self->fact_values = g_ptr_array_new_with_free_func(g_free);
	return self;
}

/**
 * lrs_infobox_ref:
 * @self: a #LrsInfobox
 *
 * Returns: (transfer full): @self with an extra reference
 */
LrsInfobox *
lrs_infobox_ref(
	LrsInfobox  *self
){
	g_return_val_if_fail(self != NULL, NULL);
	g_atomic_int_inc(&self->ref_count);
	return self;
}

/**
 * lrs_infobox_unref:
 * @self: (transfer full): a #LrsInfobox
 *
 * Drops a reference.
 */
void
lrs_infobox_unref(
	LrsInfobox  *self
){
	if (self == NULL)
		return;
	if (!g_atomic_int_dec_and_test(&self->ref_count))
		return;
	g_free(self->provider);
	g_free(self->title);
	g_free(self->subtitle);
	g_free(self->body);
	g_free(self->url);
	g_free(self->image);
	g_free(self->swatch);
	g_ptr_array_unref(self->fact_keys);
	g_ptr_array_unref(self->fact_values);
	g_free(self);
}

/**
 * lrs_infobox_add_fact:
 * @self: a #LrsInfobox
 * @key: the label
 * @value: the value
 *
 * Appends a labelled fact; order is preserved for display.
 */
void
lrs_infobox_add_fact(
	LrsInfobox   *self,
	const gchar  *key,
	const gchar  *value
){
	g_return_if_fail(self != NULL);
	g_return_if_fail(key != NULL);

	g_ptr_array_add(self->fact_keys, g_strdup(key));
	g_ptr_array_add(self->fact_values, g_strdup(value != NULL ? value : ""));
}

/* ------------------------------------------------------------------------ */
/* LrsEngineStatus                                                          */
/* ------------------------------------------------------------------------ */

/**
 * lrs_engine_status_new:
 * @engine_id: the engine id
 * @state: the outcome
 *
 * Returns: (transfer full): a new #LrsEngineStatus
 */
LrsEngineStatus *
lrs_engine_status_new(
	const gchar     *engine_id,
	LrsEngineState   state
){
	LrsEngineStatus *self;

	self = g_new0(LrsEngineStatus, 1);
	self->ref_count = 1;
	self->engine_id = g_strdup(engine_id != NULL ? engine_id : "");
	self->state = state;
	return self;
}

/**
 * lrs_engine_status_ref:
 * @self: a #LrsEngineStatus
 *
 * Returns: (transfer full): @self with an extra reference
 */
LrsEngineStatus *
lrs_engine_status_ref(
	LrsEngineStatus  *self
){
	g_return_val_if_fail(self != NULL, NULL);
	g_atomic_int_inc(&self->ref_count);
	return self;
}

/**
 * lrs_engine_status_unref:
 * @self: (transfer full): a #LrsEngineStatus
 *
 * Drops a reference.
 */
void
lrs_engine_status_unref(
	LrsEngineStatus  *self
){
	if (self == NULL)
		return;
	if (!g_atomic_int_dec_and_test(&self->ref_count))
		return;
	g_free(self->engine_id);
	g_free(self->engine_name);
	g_free(self->message);
	g_free(self);
}

/* ------------------------------------------------------------------------ */
/* LrsSearchResponse                                                        */
/* ------------------------------------------------------------------------ */

/**
 * lrs_search_response_new:
 * @query: the query being answered; a reference is taken
 *
 * Returns: (transfer full): an empty #LrsSearchResponse
 */
LrsSearchResponse *
lrs_search_response_new(
	LrsQuery  *query
){
	LrsSearchResponse *self;

	g_return_val_if_fail(query != NULL, NULL);

	self = g_new0(LrsSearchResponse, 1);
	self->ref_count = 1;
	self->query = lrs_query_ref(query);
	self->results = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_result_unref);
	self->infoboxes = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_infobox_unref);
	self->statuses = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_engine_status_unref);
	self->suggestions = g_ptr_array_new_with_free_func(g_free);
	self->hidden = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_result_unref);
	self->warnings = g_ptr_array_new_with_free_func(g_free);
	self->created = g_get_real_time() / G_USEC_PER_SEC;
	return self;
}

/**
 * lrs_search_response_ref:
 * @self: a #LrsSearchResponse
 *
 * Returns: (transfer full): @self with an extra reference
 */
LrsSearchResponse *
lrs_search_response_ref(
	LrsSearchResponse  *self
){
	g_return_val_if_fail(self != NULL, NULL);
	g_atomic_int_inc(&self->ref_count);
	return self;
}

/**
 * lrs_search_response_unref:
 * @self: (transfer full): a #LrsSearchResponse
 *
 * Drops a reference.
 */
void
lrs_search_response_unref(
	LrsSearchResponse  *self
){
	if (self == NULL)
		return;
	if (!g_atomic_int_dec_and_test(&self->ref_count))
		return;
	lrs_query_unref(self->query);
	g_ptr_array_unref(self->results);
	g_ptr_array_unref(self->infoboxes);
	g_ptr_array_unref(self->statuses);
	g_ptr_array_unref(self->suggestions);
	g_ptr_array_unref(self->hidden);
	g_ptr_array_unref(self->warnings);
	g_free(self->redirect);
	g_free(self);
}

/**
 * lrs_search_response_add_warning:
 * @self: a #LrsSearchResponse
 * @text: one line saying what degraded, e.g. "relevance filter off: ..."
 *
 * Records something that made this answer worse without failing it, for
 * every surface to show. Empty text and a line already recorded are
 * ignored, so a repeated failure is shown once.
 */
void
lrs_search_response_add_warning(
	LrsSearchResponse  *self,
	const gchar        *text
){
	guint i;

	g_return_if_fail(self != NULL);
	if (text == NULL || text[0] == '\0')
		return;
	for (i = 0; i < self->warnings->len; i++) {
		if (g_strcmp0(g_ptr_array_index(self->warnings, i), text) == 0)
			return;
	}
	g_ptr_array_add(self->warnings, g_strdup(text));
}

/**
 * lrs_search_response_count_failed:
 * @self: a #LrsSearchResponse
 *
 * Returns: how many engines failed (see lrs_engine_state_is_failure())
 */
guint
lrs_search_response_count_failed(
	const LrsSearchResponse  *self
){
	guint i;
	guint n;

	g_return_val_if_fail(self != NULL, 0);

	n = 0;
	for (i = 0; i < self->statuses->len; i++) {
		LrsEngineStatus *status = g_ptr_array_index(self->statuses, i);

		if (lrs_engine_state_is_failure(status->state))
			n++;
	}
	return n;
}

/**
 * lrs_search_response_all_failed:
 * @self: a #LrsSearchResponse
 *
 * True when engines were attempted and none produced an answer (OK or
 * EMPTY). Suspended engines count as not answering. A response with no
 * statuses at all (a bang redirect) is not a failure.
 *
 * Returns: %TRUE if every selected engine failed
 */
gboolean
lrs_search_response_all_failed(
	const LrsSearchResponse  *self
){
	guint i;

	g_return_val_if_fail(self != NULL, FALSE);

	if (self->statuses->len == 0)
		return FALSE;
	for (i = 0; i < self->statuses->len; i++) {
		LrsEngineStatus *status = g_ptr_array_index(self->statuses, i);

		if (status->state == LRS_ENGINE_STATE_OK ||
		    status->state == LRS_ENGINE_STATE_EMPTY)
			return FALSE;
	}
	return TRUE;
}

/**
 * lrs_search_response_describe_hidden:
 * @self: a #LrsSearchResponse
 *
 * The one-line disclosure every surface shows for hidden results:
 * "3 hidden by Jev", or "3 hidden by filters" when several filters hid
 * them.
 *
 * Returns: (transfer full) (nullable): the text, %NULL when nothing was
 *   hidden
 */
gchar *
lrs_search_response_describe_hidden(
	const LrsSearchResponse  *self
){
	const gchar *by;
	guint i;

	g_return_val_if_fail(self != NULL, NULL);

	if (self->hidden->len == 0)
		return NULL;
	by = ((LrsResult *)g_ptr_array_index(self->hidden, 0))->hidden_by;
	for (i = 1; i < self->hidden->len; i++) {
		if (g_strcmp0(by, ((LrsResult *)g_ptr_array_index(self->hidden, i))->hidden_by) != 0) {
			by = "filters";
			break;
		}
	}
	return g_strdup_printf("%u hidden by %s", self->hidden->len, by != NULL ? by : "filters");
}

/* ------------------------------------------------------------------------ */
/* Publication times                                                        */
/* ------------------------------------------------------------------------ */

static gint
month_number(
	const gchar  *name
){
	static const gchar * const months[] = {
		"jan", "feb", "mar", "apr", "may", "jun", "jul", "aug", "sep", "oct", "nov", "dec"
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(months); i++) {
		if (g_ascii_strncasecmp(name, months[i], 3) == 0)
			return (gint)i + 1;
	}
	return 0;
}

/* "3 days ago", "an hour ago", "yesterday" */
static gboolean
parse_relative(
	const gchar  *text,
	gint64        now,
	gint64       *out_usec
){
	static const struct { const gchar *unit; gint64 usec; } units[] = {
		{ "second", G_GINT64_CONSTANT(1000000) }, { "sec", G_GINT64_CONSTANT(1000000) },
		{ "minute", G_GINT64_CONSTANT(60000000) }, { "min", G_GINT64_CONSTANT(60000000) },
		{ "hour", G_GINT64_CONSTANT(3600000000) }, { "day", G_GINT64_CONSTANT(86400000000) },
		{ "week", G_GINT64_CONSTANT(604800000000) }, { "month", G_GINT64_CONSTANT(2629746000000) },
		{ "year", G_GINT64_CONSTANT(31556952000000) }
	};
	g_autofree gchar *lower = g_ascii_strdown(text, -1);
	gchar *rest;
	gint64 amount;
	guint i;

	if (strcmp(g_strstrip(lower), "yesterday") == 0) {
		*out_usec = now - G_GINT64_CONSTANT(86400000000);
		return TRUE;
	}
	if (strcmp(lower, "today") == 0 || strcmp(lower, "just now") == 0) {
		*out_usec = now;
		return TRUE;
	}
	if (!g_str_has_suffix(lower, " ago"))
		return FALSE;
	if (g_str_has_prefix(lower, "a ") || g_str_has_prefix(lower, "an ")) {
		amount = 1;
		rest = strchr(lower, ' ') + 1;
	} else {
		amount = g_ascii_strtoll(lower, &rest, 10);
		if (rest == lower || amount < 0)
			return FALSE;
		while (*rest == ' ')
			rest++;
	}
	for (i = 0; i < G_N_ELEMENTS(units); i++) {
		if (g_str_has_prefix(rest, units[i].unit)) {
			*out_usec = now - amount * units[i].usec;
			return TRUE;
		}
	}
	return FALSE;
}

/**
 * lrs_parse_published:
 * @text: a publication date as an engine gives it
 * @now: the reference for relative dates, microseconds since the epoch
 * @out_usec: (out): the time in microseconds since the epoch (UTC)
 *
 * Understands ISO 8601 ("2026-10-01", "2026-10-01T12:00:00+02:00"),
 * RFC 2822 ("Thu, 01 Oct 2026 12:00:00 GMT"), "Oct 1, 2026",
 * "1 Oct 2026", relative forms ("3 days ago", "yesterday") and UNIX
 * seconds or milliseconds.
 *
 * Returns: %TRUE if @text is a date
 */
gboolean
lrs_parse_published(
	const gchar  *text,
	gint64        now,
	gint64       *out_usec
){
	g_autoptr(GTimeZone) utc = NULL;
	g_autoptr(GDateTime) dt = NULL;
	g_autofree gchar *work = NULL;
	gint day = 0;
	gint year = 0;
	gint month = 0;
	gchar mon[16] = { 0 };
	gint hh = 0;
	gint mm = 0;
	gint ss = 0;

	g_return_val_if_fail(out_usec != NULL, FALSE);
	if (text == NULL || text[0] == '\0')
		return FALSE;
	work = g_strstrip(g_strdup(text));
	utc = g_time_zone_new_utc();

	/* UNIX seconds or milliseconds */
	{
		gchar *end;
		gint64 n = g_ascii_strtoll(work, &end, 10);

		if (*end == '\0' && end != work && strlen(work) >= 9) {
			*out_usec = strlen(work) >= 13 ? n * 1000 : n * G_USEC_PER_SEC;
			return TRUE;
		}
	}
	/* ISO 8601, with or without a time and a zone */
	if (strlen(work) >= 10 && g_ascii_isdigit(work[0]) && work[4] == '-' && work[7] == '-') {
		if (strlen(work) == 10) {
			gchar *full = g_strconcat(work, "T00:00:00Z", NULL);

			dt = g_date_time_new_from_iso8601(full, utc);
			g_free(full);
		} else {
			if (work[10] == ' ')
				work[10] = 'T';
			dt = g_date_time_new_from_iso8601(work, utc);
		}
		if (dt != NULL) {
			*out_usec = g_date_time_to_unix_usec(dt);
			return TRUE;
		}
	}
	/* RFC 2822: "Thu, 01 Oct 2026 12:00:00 GMT" (the zone is taken as UTC
	 * unless it is a numeric offset) */
	{
		const gchar *p = strchr(work, ',') != NULL ? strchr(work, ',') + 1 : work;
		gchar zone[16] = { 0 };

		if (sscanf(p, " %d %15s %d %d:%d:%d %15s", &day, mon, &year, &hh, &mm, &ss, zone) >= 3 &&
		    (month = month_number(mon)) > 0 && year > 1900) {
			gint64 offset = 0;

			if ((zone[0] == '+' || zone[0] == '-') && strlen(zone) == 5) {
				gint64 h = (zone[1] - '0') * 10 + (zone[2] - '0');
				gint64 m = (zone[3] - '0') * 10 + (zone[4] - '0');

				offset = (h * 3600 + m * 60) * G_USEC_PER_SEC * (zone[0] == '+' ? 1 : -1);
			}
			dt = g_date_time_new_utc(year, month, day, hh, mm, ss);
			if (dt != NULL) {
				*out_usec = g_date_time_to_unix_usec(dt) - offset;
				return TRUE;
			}
		}
	}
	/* "Oct 1, 2026" */
	if (sscanf(work, "%15s %d, %d", mon, &day, &year) == 3 && (month = month_number(mon)) > 0) {
		dt = g_date_time_new_utc(year, month, day, 0, 0, 0);
		if (dt != NULL) {
			*out_usec = g_date_time_to_unix_usec(dt);
			return TRUE;
		}
	}
	return parse_relative(work, now, out_usec);
}

/**
 * lrs_result_get_published_time:
 * @self: a #LrsResult
 * @out_usec: (out): the publication time, microseconds since the epoch
 *
 * Parses the result's free-text publication date (lrs_parse_published(),
 * relative dates against the current time).
 *
 * Returns: %TRUE if the result has a date that could be read
 */
gboolean
lrs_result_get_published_time(
	const LrsResult  *self,
	gint64           *out_usec
){
	g_return_val_if_fail(self != NULL, FALSE);
	return lrs_parse_published(self->published, g_get_real_time(), out_usec);
}
