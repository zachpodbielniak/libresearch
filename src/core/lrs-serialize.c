/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-serialize.c - the output formats shared by the CLI and the REST API */

#include "lrs-error.h"
#include "core/lrs-serialize.h"
#include "core/lrs-url.h"
#include "engine/lrs-engine.h"
#include "model/lrs-constraint.h"

#include <yaml-glib.h>
#include <string.h>

/*
 * The JSON document (schema "libresearch.search/1") is the canonical
 * machine form: the REST API returns it, `libresearch search --json`
 * prints it, and `--server` mode parses it back with
 * lrs_search_response_from_json(), so local and remote runs print the
 * same thing. YAML is the same document rendered by yaml-glib. JSONL,
 * CSV, RSS and plain text are projections of it. docs/api.org documents
 * every field.
 */

static const gchar * const result_fields[] = {
	"url", "title", "snippet", "engines", "score", "position", "category",
	"thumbnail", "image", "published", "author", "extra", NULL
};

/**
 * lrs_serialize_validate_fields:
 * @fields: (nullable) (array zero-terminated=1): requested result fields
 * @error: return location for a #GError
 *
 * Returns: %TRUE if every name is a result field
 */
gboolean
lrs_serialize_validate_fields(
	const gchar * const  *fields,
	GError              **error
){
	guint i;

	for (i = 0; fields != NULL && fields[i] != NULL; i++) {
		if (!g_strv_contains(result_fields, fields[i])) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT,
			            "unknown field '%s' (valid: url, title, snippet, engines, score, position, "
			            "category, thumbnail, image, published, author, extra)", fields[i]);
			return FALSE;
		}
	}
	return TRUE;
}

static gboolean
want(
	const gchar * const  *fields,
	const gchar          *name
){
	return fields == NULL || fields[0] == NULL || g_strv_contains(fields, name);
}

static void
add_string_or_null(
	JsonBuilder  *b,
	const gchar  *name,
	const gchar  *value
){
	json_builder_set_member_name(b, name);
	if (value != NULL)
		json_builder_add_string_value(b, value);
	else
		json_builder_add_null_value(b);
}

static gint
compare_keys(
	gconstpointer  a,
	gconstpointer  b
){
	return g_strcmp0(*(const gchar * const *)a, *(const gchar * const *)b);
}

/**
 * lrs_result_to_json:
 * @result: a result
 * @fields: (nullable) (array zero-terminated=1): fields to include, %NULL for all
 *
 * Returns: (transfer full): the result object
 */
JsonNode *
lrs_result_to_json(
	const LrsResult      *result,
	const gchar * const  *fields
){
	g_autoptr(JsonBuilder) b = json_builder_new();
	guint i;

	json_builder_begin_object(b);
	if (want(fields, "url")) {
		json_builder_set_member_name(b, "url");
		json_builder_add_string_value(b, result->url);
	}
	if (want(fields, "title")) {
		json_builder_set_member_name(b, "title");
		json_builder_add_string_value(b, result->title);
	}
	if (want(fields, "snippet"))
		add_string_or_null(b, "snippet", result->snippet);
	if (want(fields, "engines")) {
		json_builder_set_member_name(b, "engines");
		json_builder_begin_array(b);
		for (i = 0; i < result->engines->len; i++)
			json_builder_add_string_value(b, g_ptr_array_index(result->engines, i));
		json_builder_end_array(b);
	}
	if (want(fields, "score")) {
		json_builder_set_member_name(b, "score");
		/* rounded so output is stable and comparable across runs */
		json_builder_add_double_value(b, (gdouble)(gint64)(result->score * 1e6 + 0.5) / 1e6);
	}
	if (want(fields, "position")) {
		json_builder_set_member_name(b, "position");
		json_builder_add_int_value(b, result->position);
	}
	if (want(fields, "category")) {
		json_builder_set_member_name(b, "category");
		json_builder_add_string_value(b, lrs_category_to_string(result->category));
	}
	if (want(fields, "thumbnail"))
		add_string_or_null(b, "thumbnail", result->thumbnail);
	if (want(fields, "image"))
		add_string_or_null(b, "image", result->image);
	if (want(fields, "published"))
		add_string_or_null(b, "published", result->published);
	if (want(fields, "author"))
		add_string_or_null(b, "author", result->author);
	if (want(fields, "extra")) {
		g_autoptr(GPtrArray) keys = g_ptr_array_new();
		GHashTableIter iter;
		gpointer key;

		g_hash_table_iter_init(&iter, result->extra);
		while (g_hash_table_iter_next(&iter, &key, NULL))
			g_ptr_array_add(keys, key);
		g_ptr_array_sort(keys, compare_keys);
		json_builder_set_member_name(b, "extra");
		json_builder_begin_object(b);
		for (i = 0; i < keys->len; i++) {
			json_builder_set_member_name(b, g_ptr_array_index(keys, i));
			json_builder_add_string_value(b, g_hash_table_lookup(result->extra,
			                                                     g_ptr_array_index(keys, i)));
		}
		json_builder_end_object(b);
	}
	/* only on hidden results: who hid it */
	if (result->hidden_by != NULL) {
		json_builder_set_member_name(b, "hidden_by");
		json_builder_add_string_value(b, result->hidden_by);
	}
	json_builder_end_object(b);
	return json_builder_get_root(b);
}

/**
 * lrs_infobox_to_json:
 * @infobox: an infobox
 *
 * Returns: (transfer full): the infobox object
 */
JsonNode *
lrs_infobox_to_json(
	const LrsInfobox  *infobox
){
	g_autoptr(JsonBuilder) b = json_builder_new();
	guint i;

	json_builder_begin_object(b);
	json_builder_set_member_name(b, "provider");
	json_builder_add_string_value(b, infobox->provider);
	json_builder_set_member_name(b, "title");
	json_builder_add_string_value(b, infobox->title);
	add_string_or_null(b, "subtitle", infobox->subtitle);
	add_string_or_null(b, "body", infobox->body);
	add_string_or_null(b, "url", infobox->url);
	add_string_or_null(b, "image", infobox->image);
	add_string_or_null(b, "swatch", infobox->swatch);
	json_builder_set_member_name(b, "facts");
	json_builder_begin_array(b);
	for (i = 0; i < infobox->fact_keys->len; i++) {
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "key");
		json_builder_add_string_value(b, g_ptr_array_index(infobox->fact_keys, i));
		json_builder_set_member_name(b, "value");
		json_builder_add_string_value(b, g_ptr_array_index(infobox->fact_values, i));
		json_builder_end_object(b);
	}
	json_builder_end_array(b);
	json_builder_end_object(b);
	return json_builder_get_root(b);
}

/**
 * lrs_engine_status_to_json:
 * @status: an engine's status for one search
 *
 * Returns: (transfer full): the status object of the search document's
 *   "engines" list
 */
JsonNode *
lrs_engine_status_to_json(
	const LrsEngineStatus  *status
){
	g_autoptr(JsonBuilder) b = json_builder_new();

	json_builder_begin_object(b);
	json_builder_set_member_name(b, "id");
	json_builder_add_string_value(b, status->engine_id);
	add_string_or_null(b, "name", status->engine_name);
	json_builder_set_member_name(b, "state");
	json_builder_add_string_value(b, lrs_engine_state_to_string(status->state));
	json_builder_set_member_name(b, "http_status");
	json_builder_add_int_value(b, status->http_status);
	json_builder_set_member_name(b, "results");
	json_builder_add_int_value(b, status->n_results);
	json_builder_set_member_name(b, "elapsed_ms");
	json_builder_add_int_value(b, status->elapsed_ms);
	json_builder_set_member_name(b, "cached");
	json_builder_add_boolean_value(b, status->cached);
	add_string_or_null(b, "message", status->message);
	json_builder_end_object(b);
	return json_builder_get_root(b);
}

/**
 * lrs_search_response_to_json:
 * @response: a response
 * @fields: (nullable) (array zero-terminated=1): result fields to include
 *
 * Returns: (transfer full): the "libresearch.search/1" document
 */
JsonNode *
lrs_search_response_to_json(
	const LrsSearchResponse  *response,
	const gchar * const      *fields
){
	g_autoptr(JsonBuilder) b = json_builder_new();
	const LrsQuery *query = response->query;
	guint i;

	json_builder_begin_object(b);
	json_builder_set_member_name(b, "schema");
	json_builder_add_string_value(b, LRS_SEARCH_SCHEMA);

	json_builder_set_member_name(b, "query");
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "q");
	json_builder_add_string_value(b, query->text);
	json_builder_set_member_name(b, "category");
	json_builder_add_string_value(b, lrs_category_to_string(query->category));
	json_builder_set_member_name(b, "page");
	json_builder_add_int_value(b, query->page);
	add_string_or_null(b, "language", query->language);
	json_builder_set_member_name(b, "safesearch");
	json_builder_add_string_value(b, lrs_safesearch_to_string(query->safesearch));
	json_builder_set_member_name(b, "time_range");
	json_builder_add_string_value(b, lrs_time_range_to_string(query->time_range));
	json_builder_set_member_name(b, "engines");
	if (query->engines != NULL) {
		json_builder_begin_array(b);
		for (i = 0; query->engines[i] != NULL; i++)
			json_builder_add_string_value(b, query->engines[i]);
		json_builder_end_array(b);
	} else {
		json_builder_add_null_value(b);
	}
	json_builder_end_object(b);

	json_builder_set_member_name(b, "results");
	json_builder_begin_array(b);
	for (i = 0; i < response->results->len; i++)
		json_builder_add_value(b, lrs_result_to_json(g_ptr_array_index(response->results, i), fields));
	json_builder_end_array(b);

	json_builder_set_member_name(b, "hidden");
	json_builder_begin_array(b);
	for (i = 0; i < response->hidden->len; i++)
		json_builder_add_value(b, lrs_result_to_json(g_ptr_array_index(response->hidden, i), fields));
	json_builder_end_array(b);

	json_builder_set_member_name(b, "infoboxes");
	json_builder_begin_array(b);
	for (i = 0; i < response->infoboxes->len; i++)
		json_builder_add_value(b, lrs_infobox_to_json(g_ptr_array_index(response->infoboxes, i)));
	json_builder_end_array(b);

	json_builder_set_member_name(b, "engines");
	json_builder_begin_array(b);
	for (i = 0; i < response->statuses->len; i++)
		json_builder_add_value(b, lrs_engine_status_to_json(g_ptr_array_index(response->statuses, i)));
	json_builder_end_array(b);

	json_builder_set_member_name(b, "suggestions");
	json_builder_begin_array(b);
	for (i = 0; i < response->suggestions->len; i++)
		json_builder_add_string_value(b, g_ptr_array_index(response->suggestions, i));
	json_builder_end_array(b);

	/* what degraded the answer without failing it (a filter that could
	 * not run), one line each */
	json_builder_set_member_name(b, "warnings");
	json_builder_begin_array(b);
	for (i = 0; i < response->warnings->len; i++)
		json_builder_add_string_value(b, g_ptr_array_index(response->warnings, i));
	json_builder_end_array(b);

	add_string_or_null(b, "redirect", response->redirect);
	json_builder_set_member_name(b, "elapsed_ms");
	json_builder_add_int_value(b, response->elapsed_ms);
	json_builder_set_member_name(b, "created");
	json_builder_add_int_value(b, response->created);
	json_builder_end_object(b);
	return json_builder_get_root(b);
}

/* ------------------------------------------------------------------------ */
/* Parsing a document back (remote CLI mode)                                */
/* ------------------------------------------------------------------------ */

static const gchar *
obj_string(
	JsonObject   *obj,
	const gchar  *name
){
	JsonNode *node;

	if (obj == NULL || !json_object_has_member(obj, name))
		return NULL;
	node = json_object_get_member(obj, name);
	if (!JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;
	return json_node_get_string(node);
}

static gint64
obj_int(
	JsonObject   *obj,
	const gchar  *name
){
	JsonNode *node;

	if (obj == NULL || !json_object_has_member(obj, name))
		return 0;
	node = json_object_get_member(obj, name);
	if (!JSON_NODE_HOLDS_VALUE(node))
		return 0;
	if (json_node_get_value_type(node) == G_TYPE_DOUBLE)
		return (gint64)json_node_get_double(node);
	if (json_node_get_value_type(node) == G_TYPE_INT64)
		return json_node_get_int(node);
	return 0;
}

static JsonArray *
obj_array(
	JsonObject   *obj,
	const gchar  *name
){
	JsonNode *node;

	if (obj == NULL || !json_object_has_member(obj, name))
		return NULL;
	node = json_object_get_member(obj, name);
	return JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node) : NULL;
}

/* One result object back into a result, or NULL when it has no URL. */
static LrsResult *
result_from_json(
	JsonObject  *r
){
	LrsResult *result;
	LrsCategory category;
	JsonArray *engines;
	JsonObject *extra;
	guint j;

	if (r == NULL || obj_string(r, "url") == NULL)
		return NULL;
	result = lrs_result_new(obj_string(r, "url"), obj_string(r, "title"), obj_string(r, "snippet"));
	result->thumbnail = g_strdup(obj_string(r, "thumbnail"));
	result->image = g_strdup(obj_string(r, "image"));
	result->published = g_strdup(obj_string(r, "published"));
	result->author = g_strdup(obj_string(r, "author"));
	result->position = (guint)obj_int(r, "position");
	if (json_object_has_member(r, "score"))
		result->score = json_object_get_double_member(r, "score");
	if (lrs_category_from_string(obj_string(r, "category"), &category))
		result->category = category;
	engines = obj_array(r, "engines");
	for (j = 0; engines != NULL && j < json_array_get_length(engines); j++)
		lrs_result_add_engine(result, json_array_get_string_element(engines, j));
	extra = json_object_has_member(r, "extra") ? json_object_get_object_member(r, "extra") : NULL;
	if (extra != NULL) {
		g_autoptr(GList) members = json_object_get_members(extra);
		GList *l;

		for (l = members; l != NULL; l = l->next)
			lrs_result_set_extra(result, l->data, obj_string(extra, l->data));
	}
	lrs_result_hide(result, obj_string(r, "hidden_by"));
	return result;
}

/**
 * lrs_search_response_from_json:
 * @node: a "libresearch.search/1" document
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the response
 */
LrsSearchResponse *
lrs_search_response_from_json(
	JsonNode  *node,
	GError   **error
){
	g_autoptr(LrsQuery) query = NULL;
	LrsSearchResponse *response;
	JsonObject *root;
	JsonObject *q;
	JsonArray *array;
	LrsCategory category;
	guint i;

	if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node) ||
	    g_strcmp0(obj_string(json_node_get_object(node), "schema"), LRS_SEARCH_SCHEMA) != 0) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_PARSE, "not a %s document", LRS_SEARCH_SCHEMA);
		return NULL;
	}
	root = json_node_get_object(node);
	q = json_object_has_member(root, "query") ? json_object_get_object_member(root, "query") : NULL;
	query = lrs_query_new(obj_string(q, "q"));
	if (lrs_category_from_string(obj_string(q, "category"), &category))
		query->category = category;
	query->page = (guint)MAX(obj_int(q, "page"), 1);
	lrs_query_set_language(query, obj_string(q, "language"));

	response = lrs_search_response_new(query);
	array = obj_array(root, "results");
	for (i = 0; array != NULL && i < json_array_get_length(array); i++) {
		LrsResult *result = result_from_json(json_array_get_object_element(array, i));

		if (result != NULL)
			g_ptr_array_add(response->results, result);
	}
	array = obj_array(root, "hidden");
	for (i = 0; array != NULL && i < json_array_get_length(array); i++) {
		LrsResult *result = result_from_json(json_array_get_object_element(array, i));

		if (result != NULL)
			g_ptr_array_add(response->hidden, result);
	}

	array = obj_array(root, "infoboxes");
	for (i = 0; array != NULL && i < json_array_get_length(array); i++) {
		JsonObject *o = json_array_get_object_element(array, i);
		LrsInfobox *box;
		JsonArray *facts;
		guint j;

		if (o == NULL)
			continue;
		box = lrs_infobox_new(obj_string(o, "provider"), obj_string(o, "title"));
		box->subtitle = g_strdup(obj_string(o, "subtitle"));
		box->body = g_strdup(obj_string(o, "body"));
		box->url = g_strdup(obj_string(o, "url"));
		box->image = g_strdup(obj_string(o, "image"));
		box->swatch = g_strdup(obj_string(o, "swatch"));
		facts = obj_array(o, "facts");
		for (j = 0; facts != NULL && j < json_array_get_length(facts); j++) {
			JsonObject *fact = json_array_get_object_element(facts, j);

			if (fact != NULL && obj_string(fact, "key") != NULL)
				lrs_infobox_add_fact(box, obj_string(fact, "key"), obj_string(fact, "value"));
		}
		g_ptr_array_add(response->infoboxes, box);
	}

	array = obj_array(root, "engines");
	for (i = 0; array != NULL && i < json_array_get_length(array); i++) {
		JsonObject *o = json_array_get_object_element(array, i);
		LrsEngineState state = LRS_ENGINE_STATE_FETCH_ERROR;
		LrsEngineStatus *status;

		if (o == NULL)
			continue;
		(void)lrs_engine_state_from_string(obj_string(o, "state"), &state);
		status = lrs_engine_status_new(obj_string(o, "id"), state);
		status->engine_name = g_strdup(obj_string(o, "name"));
		status->http_status = (guint)obj_int(o, "http_status");
		status->n_results = (guint)obj_int(o, "results");
		status->elapsed_ms = obj_int(o, "elapsed_ms");
		status->cached = json_object_has_member(o, "cached") &&
			json_object_get_boolean_member(o, "cached");
		status->message = g_strdup(obj_string(o, "message"));
		g_ptr_array_add(response->statuses, status);
	}

	array = obj_array(root, "suggestions");
	for (i = 0; array != NULL && i < json_array_get_length(array); i++) {
		const gchar *s = json_array_get_string_element(array, i);

		if (s != NULL)
			g_ptr_array_add(response->suggestions, g_strdup(s));
	}
	array = obj_array(root, "warnings");
	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
		lrs_search_response_add_warning(response, json_array_get_string_element(array, i));
	response->redirect = g_strdup(obj_string(root, "redirect"));
	response->elapsed_ms = obj_int(root, "elapsed_ms");
	if (json_object_has_member(root, "created"))
		response->created = obj_int(root, "created");
	return response;
}

/**
 * lrs_search_response_to_searxng_json:
 * @response: a response
 *
 * Renders the response in the shape SearXNG's `format=json` uses, so
 * tools written for SearXNG work against libresearch unchanged.
 *
 * Returns: (transfer full): the document
 */
JsonNode *
lrs_search_response_to_searxng_json(
	const LrsSearchResponse  *response
){
	g_autoptr(JsonBuilder) b = json_builder_new();
	guint i;
	guint j;

	json_builder_begin_object(b);
	json_builder_set_member_name(b, "query");
	json_builder_add_string_value(b, response->query->text);
	json_builder_set_member_name(b, "number_of_results");
	json_builder_add_int_value(b, response->results->len);

	json_builder_set_member_name(b, "results");
	json_builder_begin_array(b);
	for (i = 0; i < response->results->len; i++) {
		LrsResult *r = g_ptr_array_index(response->results, i);
		g_autofree gchar *host = lrs_url_get_host(r->url);

		json_builder_begin_object(b);
		json_builder_set_member_name(b, "url");
		json_builder_add_string_value(b, r->url);
		json_builder_set_member_name(b, "title");
		json_builder_add_string_value(b, r->title);
		json_builder_set_member_name(b, "content");
		json_builder_add_string_value(b, r->snippet != NULL ? r->snippet : "");
		json_builder_set_member_name(b, "engine");
		json_builder_add_string_value(b, r->engines->len > 0 ?
		                              (const gchar *)g_ptr_array_index(r->engines, 0) : "");
		json_builder_set_member_name(b, "engines");
		json_builder_begin_array(b);
		for (j = 0; j < r->engines->len; j++)
			json_builder_add_string_value(b, g_ptr_array_index(r->engines, j));
		json_builder_end_array(b);
		json_builder_set_member_name(b, "positions");
		json_builder_begin_array(b);
		json_builder_add_int_value(b, r->position);
		json_builder_end_array(b);
		json_builder_set_member_name(b, "score");
		json_builder_add_double_value(b, r->score);
		json_builder_set_member_name(b, "category");
		json_builder_add_string_value(b, r->category == LRS_CATEGORY_WEB ? "general" :
		                              lrs_category_to_string(r->category));
		json_builder_set_member_name(b, "parsed_url");
		json_builder_begin_array(b);
		json_builder_add_string_value(b, host != NULL ? host : "");
		json_builder_end_array(b);
		if (r->thumbnail != NULL) {
			json_builder_set_member_name(b, "thumbnail");
			json_builder_add_string_value(b, r->thumbnail);
		}
		if (r->image != NULL) {
			json_builder_set_member_name(b, "img_src");
			json_builder_add_string_value(b, r->image);
		}
		if (r->published != NULL) {
			json_builder_set_member_name(b, "publishedDate");
			json_builder_add_string_value(b, r->published);
		}
		if (r->author != NULL) {
			json_builder_set_member_name(b, "author");
			json_builder_add_string_value(b, r->author);
		}
		json_builder_end_object(b);
	}
	json_builder_end_array(b);

	json_builder_set_member_name(b, "answers");
	json_builder_begin_array(b);
	for (i = 0; i < response->infoboxes->len; i++) {
		LrsInfobox *box = g_ptr_array_index(response->infoboxes, i);

		if (g_strcmp0(box->provider, "wikipedia") != 0 && g_strcmp0(box->provider, "dictionary") != 0)
			json_builder_add_string_value(b, box->title);
	}
	json_builder_end_array(b);
	json_builder_set_member_name(b, "corrections");
	json_builder_begin_array(b);
	json_builder_end_array(b);

	json_builder_set_member_name(b, "infoboxes");
	json_builder_begin_array(b);
	for (i = 0; i < response->infoboxes->len; i++) {
		LrsInfobox *box = g_ptr_array_index(response->infoboxes, i);

		if (g_strcmp0(box->provider, "wikipedia") != 0 && g_strcmp0(box->provider, "dictionary") != 0)
			continue;
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "infobox");
		json_builder_add_string_value(b, box->title);
		json_builder_set_member_name(b, "id");
		json_builder_add_string_value(b, box->url != NULL ? box->url : box->title);
		json_builder_set_member_name(b, "content");
		json_builder_add_string_value(b, box->body != NULL ? box->body : "");
		json_builder_set_member_name(b, "engine");
		json_builder_add_string_value(b, box->provider);
		json_builder_set_member_name(b, "urls");
		json_builder_begin_array(b);
		if (box->url != NULL) {
			json_builder_begin_object(b);
			json_builder_set_member_name(b, "title");
			json_builder_add_string_value(b, box->provider);
			json_builder_set_member_name(b, "url");
			json_builder_add_string_value(b, box->url);
			json_builder_end_object(b);
		}
		json_builder_end_array(b);
		json_builder_end_object(b);
	}
	json_builder_end_array(b);

	json_builder_set_member_name(b, "suggestions");
	json_builder_begin_array(b);
	for (i = 0; i < response->suggestions->len; i++)
		json_builder_add_string_value(b, g_ptr_array_index(response->suggestions, i));
	json_builder_end_array(b);

	json_builder_set_member_name(b, "unresponsive_engines");
	json_builder_begin_array(b);
	for (i = 0; i < response->statuses->len; i++) {
		LrsEngineStatus *status = g_ptr_array_index(response->statuses, i);

		if (!lrs_engine_state_is_failure(status->state) &&
		    status->state != LRS_ENGINE_STATE_SUSPENDED)
			continue;
		json_builder_begin_array(b);
		json_builder_add_string_value(b, status->engine_id);
		json_builder_add_string_value(b, lrs_engine_state_to_string(status->state));
		json_builder_end_array(b);
	}
	json_builder_end_array(b);
	json_builder_end_object(b);
	return json_builder_get_root(b);
}

/**
 * lrs_engines_to_json:
 * @engines: (element-type LrsEngine): engines
 * @health: (nullable): health tracker for live statistics
 *
 * Returns: (transfer full): the "libresearch.engines/1" document
 */
JsonNode *
lrs_engines_to_json(
	GPtrArray        *engines,
	LrsEngineHealth  *health
){
	g_autoptr(JsonBuilder) b = json_builder_new();
	guint i;
	gint c;

	json_builder_begin_object(b);
	json_builder_set_member_name(b, "schema");
	json_builder_add_string_value(b, "libresearch.engines/1");
	json_builder_set_member_name(b, "engines");
	json_builder_begin_array(b);
	for (i = 0; i < engines->len; i++) {
		LrsEngine *engine = g_ptr_array_index(engines, i);

		json_builder_begin_object(b);
		json_builder_set_member_name(b, "id");
		json_builder_add_string_value(b, lrs_engine_get_id(engine));
		json_builder_set_member_name(b, "name");
		json_builder_add_string_value(b, lrs_engine_get_name(engine));
		add_string_or_null(b, "description", lrs_engine_get_description(engine));
		add_string_or_null(b, "homepage", lrs_engine_get_homepage(engine));
		json_builder_set_member_name(b, "categories");
		json_builder_begin_array(b);
		for (c = 0; c < LRS_CATEGORY_COUNT; c++) {
			if (lrs_engine_supports_category(engine, (LrsCategory)c))
				json_builder_add_string_value(b, lrs_category_to_string((LrsCategory)c));
		}
		json_builder_end_array(b);
		json_builder_set_member_name(b, "enabled");
		json_builder_add_boolean_value(b, lrs_engine_get_enabled(engine));
		add_string_or_null(b, "disabled_reason", lrs_engine_get_disabled_reason(engine));
		json_builder_set_member_name(b, "weight");
		json_builder_add_double_value(b, lrs_engine_get_weight(engine));
		json_builder_set_member_name(b, "paging");
		json_builder_add_boolean_value(b, lrs_engine_get_paging(engine));
		add_string_or_null(b, "source", lrs_engine_get_source(engine));
		if (health != NULL) {
			g_autoptr(LrsEngineStats) stats = lrs_engine_health_get_stats(health, lrs_engine_get_id(engine));

			json_builder_set_member_name(b, "health");
			json_builder_add_value(b, lrs_engine_stats_to_json(stats));
		}
		json_builder_end_object(b);
	}
	json_builder_end_array(b);
	json_builder_end_object(b);
	return json_builder_get_root(b);
}

/**
 * lrs_bangs_to_json:
 * @bangs: (element-type LrsBang): bangs
 *
 * Returns: (transfer full): the "libresearch.bangs/1" document
 */
JsonNode *
lrs_bangs_to_json(
	GPtrArray  *bangs
){
	g_autoptr(JsonBuilder) b = json_builder_new();
	guint i;
	guint j;

	json_builder_begin_object(b);
	json_builder_set_member_name(b, "schema");
	json_builder_add_string_value(b, "libresearch.bangs/1");
	json_builder_set_member_name(b, "bangs");
	json_builder_begin_array(b);
	for (i = 0; i < bangs->len; i++) {
		LrsBang *bang = g_ptr_array_index(bangs, i);

		json_builder_begin_object(b);
		json_builder_set_member_name(b, "trigger");
		json_builder_add_string_value(b, bang->trigger);
		json_builder_set_member_name(b, "name");
		json_builder_add_string_value(b, bang->name);
		add_string_or_null(b, "url", bang->url);
		add_string_or_null(b, "category", bang->category >= 0 ?
		                   lrs_category_to_string((LrsCategory)bang->category) : NULL);
		json_builder_set_member_name(b, "engines");
		if (bang->engines != NULL) {
			json_builder_begin_array(b);
			for (j = 0; bang->engines[j] != NULL; j++)
				json_builder_add_string_value(b, bang->engines[j]);
			json_builder_end_array(b);
		} else {
			json_builder_add_null_value(b);
		}
		json_builder_end_object(b);
	}
	json_builder_end_array(b);
	json_builder_end_object(b);
	return json_builder_get_root(b);
}

/**
 * lrs_error_to_json:
 * @error: an error
 *
 * Returns: (transfer full): `{"error": {"code": ..., "message": ...}}`
 */
JsonNode *
lrs_error_to_json(
	const GError  *error
){
	g_autoptr(JsonBuilder) b = json_builder_new();
	const gchar *code;

	if (error->domain == LRS_ERROR)
		code = lrs_error_code_to_string(error->code);
	else if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		code = "cancelled";
	else
		code = "internal";
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "error");
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "code");
	json_builder_add_string_value(b, code);
	json_builder_set_member_name(b, "message");
	json_builder_add_string_value(b, error->message);
	json_builder_end_object(b);
	json_builder_end_object(b);
	return json_builder_get_root(b);
}

/**
 * lrs_json_to_string:
 * @node: a JSON node
 * @pretty: indent the output
 *
 * Returns: (transfer full): the JSON text, without a trailing newline
 */
gchar *
lrs_json_to_string(
	JsonNode  *node,
	gboolean   pretty
){
	g_autoptr(JsonGenerator) gen = json_generator_new();

	json_generator_set_root(gen, node);
	json_generator_set_pretty(gen, pretty);
	json_generator_set_indent(gen, 2);
	return json_generator_to_data(gen, NULL);
}

/**
 * lrs_json_to_yaml:
 * @node: a JSON node
 *
 * Returns: (transfer full): the same document as YAML
 */
gchar *
lrs_json_to_yaml(
	JsonNode  *node
){
	g_autoptr(YamlNode) yaml = yaml_node_from_json_node(node);
	g_autoptr(YamlGenerator) gen = yaml_generator_new();
	gchar *text;

	yaml_generator_set_root(gen, yaml);
	text = yaml_generator_to_data(gen, NULL, NULL);
	return text != NULL ? text : g_strdup("");
}

static void
csv_field(
	GString      *out,
	const gchar  *value
){
	const gchar *p;

	/* quote everything, double embedded quotes, flatten newlines */
	g_string_append_c(out, '"');
	for (p = value != NULL ? value : ""; *p != '\0'; p++) {
		if (*p == '"')
			g_string_append(out, "\"\"");
		else if (*p == '\n' || *p == '\r')
			g_string_append_c(out, ' ');
		else
			g_string_append_c(out, *p);
	}
	g_string_append_c(out, '"');
}

static gchar *
join_engines(
	const LrsResult  *result,
	const gchar      *separator
){
	GString *out = g_string_new(NULL);
	guint i;

	for (i = 0; i < result->engines->len; i++) {
		if (i > 0)
			g_string_append(out, separator);
		g_string_append(out, g_ptr_array_index(result->engines, i));
	}
	return g_string_free(out, FALSE);
}

static gchar *
format_csv(
	const LrsSearchResponse  *response,
	const gchar * const      *fields
){
	static const gchar * const default_fields[] = {
		"position", "url", "title", "snippet", "engines", "score", NULL
	};
	const gchar * const *cols = (fields != NULL && fields[0] != NULL) ? fields : default_fields;
	GString *out = g_string_new(NULL);
	guint i;
	guint c;

	for (c = 0; cols[c] != NULL; c++) {
		if (c > 0)
			g_string_append_c(out, ',');
		g_string_append(out, cols[c]);
	}
	g_string_append_c(out, '\n');
	for (i = 0; i < response->results->len; i++) {
		LrsResult *r = g_ptr_array_index(response->results, i);

		for (c = 0; cols[c] != NULL; c++) {
			g_autofree gchar *value = NULL;

			if (c > 0)
				g_string_append_c(out, ',');
			if (strcmp(cols[c], "position") == 0)
				value = g_strdup_printf("%u", i + 1);
			else if (strcmp(cols[c], "url") == 0)
				value = g_strdup(r->url);
			else if (strcmp(cols[c], "title") == 0)
				value = g_strdup(r->title);
			else if (strcmp(cols[c], "snippet") == 0)
				value = g_strdup(r->snippet);
			else if (strcmp(cols[c], "engines") == 0)
				value = join_engines(r, " ");
			else if (strcmp(cols[c], "score") == 0)
				value = g_strdup_printf("%.6f", r->score);
			else if (strcmp(cols[c], "category") == 0)
				value = g_strdup(lrs_category_to_string(r->category));
			else if (strcmp(cols[c], "thumbnail") == 0)
				value = g_strdup(r->thumbnail);
			else if (strcmp(cols[c], "image") == 0)
				value = g_strdup(r->image);
			else if (strcmp(cols[c], "published") == 0)
				value = g_strdup(r->published);
			else if (strcmp(cols[c], "author") == 0)
				value = g_strdup(r->author);
			csv_field(out, value);
		}
		g_string_append_c(out, '\n');
	}
	return g_string_free(out, FALSE);
}

static void
xml_text(
	GString      *out,
	const gchar  *element,
	const gchar  *value
){
	g_autofree gchar *escaped = g_markup_escape_text(value != NULL ? value : "", -1);

	g_string_append_printf(out, "    <%s>%s</%s>\n", element, escaped, element);
}

static gchar *
format_rss(
	const LrsSearchResponse  *response,
	const gchar              *self_url
){
	g_autofree gchar *title = g_strdup_printf("libresearch: %s", response->query->text);
	GString *out = g_string_new("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
	                            "<rss version=\"2.0\">\n<channel>\n");
	guint i;

	xml_text(out, "title", title);
	xml_text(out, "link", self_url != NULL ? self_url : "");
	xml_text(out, "description", title);
	for (i = 0; i < response->results->len; i++) {
		LrsResult *r = g_ptr_array_index(response->results, i);

		g_string_append(out, "  <item>\n");
		xml_text(out, "title", r->title);
		xml_text(out, "link", r->url);
		xml_text(out, "guid", r->url);
		xml_text(out, "description", r->snippet);
		g_string_append(out, "  </item>\n");
	}
	g_string_append(out, "</channel>\n</rss>\n");
	return g_string_free(out, FALSE);
}

/* One line of plain output: control characters (newlines, tabs) become
 * spaces so a hostile title cannot fake extra results or headers. */
static gchar *
one_line(
	const gchar  *text
){
	gchar *out = g_strdup(text != NULL ? text : "");
	gchar *p;

	for (p = out; *p != '\0'; p++) {
		if ((guchar)*p < 0x20 || *p == 0x7f)
			*p = ' ';
	}
	return out;
}

/* SGR sequences for plain output in colour. They are plain ANSI colours
 * (not 256-colour or RGB) so the terminal's own theme decides the
 * actual shades: Catppuccin, Gruvbox or anything else maps them. */
#define SGR_RESET    "\033[0m"
#define SGR_BOLD     "\033[1m"
#define SGR_DIM      "\033[2m"
#define SGR_RED      "\033[31m"
#define SGR_GREEN    "\033[32m"
#define SGR_YELLOW   "\033[33m"
#define SGR_BLUE     "\033[1;34m"
#define SGR_MAGENTA  "\033[35m"
#define SGR_CYAN     "\033[36m"

/* @sgr when colouring, "" otherwise; keeps the format strings readable. */
#define PAINT(sgr) (color ? (sgr) : "")
#define RESET      (color ? SGR_RESET : "")

/**
 * lrs_serialize_plain:
 * @response: a response
 * @fields: (nullable) (array zero-terminated=1): result fields to include
 * @color: paint the text with ANSI colours for a terminal
 *
 * Renders @response as the compact plain text of
 * %LRS_OUTPUT_FORMAT_PLAIN. With @color the same text is painted: bold
 * header, blue titles, green URLs, dim engine lists, coloured engine
 * failures. Removing the escape sequences gives exactly the uncoloured
 * text, and text from the response never carries escapes of its own
 * (control characters become spaces).
 *
 * Returns: (transfer full): the rendered text, newline terminated
 */
gchar *
lrs_serialize_plain(
	const LrsSearchResponse  *response,
	const gchar * const      *fields,
	gboolean                  color
){
	GString *out;
	guint answered = 0;
	guint i;
	guint j;

	g_return_val_if_fail(response != NULL, NULL);

	out = g_string_new(NULL);
	for (i = 0; i < response->statuses->len; i++) {
		LrsEngineStatus *s = g_ptr_array_index(response->statuses, i);

		if (s->state == LRS_ENGINE_STATE_OK || s->state == LRS_ENGINE_STATE_EMPTY)
			answered++;
	}
	if (response->redirect != NULL)
		g_string_append_printf(out, "%sredirect:%s %s%s%s\n", PAINT(SGR_BOLD), RESET,
		                       PAINT(SGR_GREEN), response->redirect, RESET);

	/* header: the query in bold (then its constraints), the counts dim */
	{
		g_autofree gchar *query_line = one_line(response->query->text);
		g_autofree gchar *hidden = lrs_search_response_describe_hidden(response);
		g_autoptr(GString) constraints = g_string_new(NULL);

		for (i = 0; response->query->constraints != NULL && i < response->query->constraints->len; i++) {
			g_autofree gchar *text = lrs_constraint_to_string(g_ptr_array_index(response->query->constraints, i));

			g_string_append_printf(constraints, " %s", text);
		}
		g_string_append_printf(out, "%s# \"%s\"%s%s%s (%s, page %u): %u results%s%s, %u/%u engines answered, %"
		                       G_GINT64_FORMAT " ms%s\n",
		                       PAINT(SGR_BOLD), query_line, constraints->str, RESET, PAINT(SGR_DIM),
		                       lrs_category_to_string(response->query->category),
		                       response->query->page, response->results->len,
		                       hidden != NULL ? ", " : "", hidden != NULL ? hidden : "", answered,
		                       response->statuses->len, response->elapsed_ms, RESET);
	}

	/* warnings right under the header, yellow, so an unfiltered or
	 * otherwise degraded answer is noticed before the results */
	for (i = 0; i < response->warnings->len; i++) {
		g_autofree gchar *warning = one_line(g_ptr_array_index(response->warnings, i));

		g_string_append_printf(out, "%s! warning: %s%s\n", PAINT(SGR_YELLOW), warning, RESET);
	}

	/* infoboxes: provider tag magenta, title bold, facts' keys dim */
	for (i = 0; i < response->infoboxes->len; i++) {
		LrsInfobox *box = g_ptr_array_index(response->infoboxes, i);
		g_autofree gchar *title = one_line(box->title);
		g_autofree gchar *subtitle = one_line(box->subtitle);

		g_string_append_printf(out, "\n%s[%s]%s %s%s%s%s%s\n", PAINT(SGR_MAGENTA), box->provider, RESET,
		                       subtitle, subtitle[0] != '\0' ? " " : "", PAINT(SGR_BOLD), title, RESET);
		if (box->body != NULL) {
			g_autofree gchar *body = one_line(box->body);

			g_string_append_printf(out, "  %s\n", body);
		}
		for (j = 0; j < box->fact_keys->len; j++) {
			g_autofree gchar *key = one_line(g_ptr_array_index(box->fact_keys, j));
			g_autofree gchar *value = one_line(g_ptr_array_index(box->fact_values, j));

			g_string_append_printf(out, "  %s%s%s%s%s%s\n", PAINT(SGR_DIM), key,
			                       key[0] != '\0' ? ":" : "", RESET, key[0] != '\0' ? " " : "  ", value);
		}
		if (box->url != NULL)
			g_string_append_printf(out, "  %s%s%s\n", PAINT(SGR_GREEN), box->url, RESET);
	}

	/* results: dim rank, blue title, green URL, dim engines */
	for (i = 0; i < response->results->len; i++) {
		LrsResult *r = g_ptr_array_index(response->results, i);
		g_autofree gchar *title = one_line(r->title);
		g_autofree gchar *url = one_line(r->url);

		g_string_append_c(out, '\n');
		if (want(fields, "title"))
			g_string_append_printf(out, "%s%u.%s %s%s%s\n", PAINT(SGR_DIM), i + 1, RESET,
			                       PAINT(SGR_BLUE), title, RESET);
		else
			g_string_append_printf(out, "%s%u.%s\n", PAINT(SGR_DIM), i + 1, RESET);
		if (want(fields, "url"))
			g_string_append_printf(out, "   %s%s%s\n", PAINT(SGR_GREEN), url, RESET);
		if (want(fields, "snippet") && r->snippet != NULL) {
			g_autofree gchar *snippet = one_line(r->snippet);

			g_string_append_printf(out, "   %s\n", snippet);
		}
		if (fields != NULL && fields[0] != NULL) {
			if (want(fields, "published") && r->published != NULL) {
				g_autofree gchar *v = one_line(r->published);

				g_string_append_printf(out, "   %spublished:%s %s\n", PAINT(SGR_DIM), RESET, v);
			}
			if (want(fields, "author") && r->author != NULL) {
				g_autofree gchar *v = one_line(r->author);

				g_string_append_printf(out, "   %sauthor:%s %s\n", PAINT(SGR_DIM), RESET, v);
			}
			if (want(fields, "image") && r->image != NULL) {
				g_autofree gchar *v = one_line(r->image);

				g_string_append_printf(out, "   %simage:%s %s\n", PAINT(SGR_DIM), RESET, v);
			}
		}
		if (want(fields, "engines")) {
			g_autofree gchar *engines = join_engines(r, ", ");

			g_string_append_printf(out, "   %s[%s]%s\n", PAINT(SGR_DIM), engines, RESET);
		}
	}

	/* hidden results, dim, so a filter's judgement can be checked */
	for (i = 0; i < response->hidden->len; i++) {
		LrsResult *r = g_ptr_array_index(response->hidden, i);
		g_autofree gchar *title = one_line(r->title);
		const gchar *relevance = lrs_result_get_extra(r, "relevance");

		if (i == 0)
			g_string_append_c(out, '\n');
		g_string_append_printf(out, "%s- hidden by %s%s%s%s: %s  %s%s\n", PAINT(SGR_DIM), r->hidden_by,
		                       relevance != NULL ? " (relevance " : "", relevance != NULL ? relevance : "",
		                       relevance != NULL ? ")" : "", title, r->url, RESET);
	}

	/* engines that did not answer: blocked/suspended yellow, failures red;
	 * engines that replied with a note (a time range they could not
	 * apply) get a "~" line in yellow */
	{
		gboolean header = FALSE;

		for (i = 0; i < response->statuses->len; i++) {
			LrsEngineStatus *s = g_ptr_array_index(response->statuses, i);
			g_autofree gchar *message = one_line(s->message);
			gboolean replied = s->state == LRS_ENGINE_STATE_OK || s->state == LRS_ENGINE_STATE_EMPTY;
			gboolean soft;

			if (replied && message[0] == '\0')
				continue;
			if (!header) {
				g_string_append_c(out, '\n');
				header = TRUE;
			}
			if (replied) {
				g_string_append_printf(out, "%s~ %s: %s%s\n", PAINT(SGR_YELLOW), s->engine_id, message, RESET);
				continue;
			}
			soft = s->state == LRS_ENGINE_STATE_BLOCKED || s->state == LRS_ENGINE_STATE_SUSPENDED ||
			       s->state == LRS_ENGINE_STATE_CANCELLED;
			g_string_append_printf(out, "%s! %s: %s%s%s%s\n", PAINT(soft ? SGR_YELLOW : SGR_RED),
			                       s->engine_id, lrs_engine_state_to_string(s->state),
			                       message[0] != '\0' ? " - " : "", message, RESET);
		}
	}
	return g_string_free(out, FALSE);
}

#undef PAINT
#undef RESET

/**
 * lrs_serialize_response:
 * @response: a response
 * @format: the output format
 * @fields: (nullable) (array zero-terminated=1): result fields to include
 * @self_url: (nullable): the URL of this search (RSS channel link)
 *
 * Returns: (transfer full): the rendered document, newline terminated
 */
gchar *
lrs_serialize_response(
	const LrsSearchResponse  *response,
	LrsOutputFormat           format,
	const gchar * const      *fields,
	const gchar              *self_url
){
	g_return_val_if_fail(response != NULL, NULL);

	switch (format) {
	case LRS_OUTPUT_FORMAT_JSON: {
		g_autoptr(JsonNode) node = lrs_search_response_to_json(response, fields);
		g_autofree gchar *text = lrs_json_to_string(node, TRUE);

		return g_strconcat(text, "\n", NULL);
	}
	case LRS_OUTPUT_FORMAT_JSONL: {
		GString *out = g_string_new(NULL);
		guint i;

		for (i = 0; i < response->results->len; i++) {
			g_autoptr(JsonNode) node = lrs_result_to_json(g_ptr_array_index(response->results, i), fields);
			g_autofree gchar *line = lrs_json_to_string(node, FALSE);

			g_string_append(out, line);
			g_string_append_c(out, '\n');
		}
		return g_string_free(out, FALSE);
	}
	case LRS_OUTPUT_FORMAT_YAML: {
		g_autoptr(JsonNode) node = lrs_search_response_to_json(response, fields);

		return lrs_json_to_yaml(node);
	}
	case LRS_OUTPUT_FORMAT_CSV:
		return format_csv(response, fields);
	case LRS_OUTPUT_FORMAT_RSS:
		return format_rss(response, self_url);
	case LRS_OUTPUT_FORMAT_PLAIN:
	default:
		return lrs_serialize_plain(response, fields, FALSE);
	}
}
