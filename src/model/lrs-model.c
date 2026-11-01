/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-model.c - the boxed value types every surface shares */

#include "lrs-error.h"
#include "model/lrs-model.h"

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
	return copy;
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
	g_free(self->redirect);
	g_free(self);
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
