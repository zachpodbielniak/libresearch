/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-lql-serialize.c - LQL results as JSON, JSON Lines, YAML, CSV and text */

#define G_LOG_DOMAIN "libresearch"

#include "libresearch.h"
#include <string.h>

/*
 * The query document (schema "libresearch.query/1") is the machine form
 * of an LQL result, shared by /api/v1/query and `libresearch query --json`;
 * `--server` mode parses it back with lrs_lql_result_from_json():
 *
 *   schema        "libresearch.query/1"
 *   query         the LQL text that ran
 *   columns       [{name, type}] in output order; type is an LQL type name
 *   rows          [{column: value}]: Timestamps as ISO 8601 strings,
 *                 Durations as "1h30m", Arrays and Records as JSON
 *   engines       the engine statuses of every search the query ran
 *   confidential  whether a search touched a confidential engine
 *   warnings      what failed without stopping the run (unread pages)
 *   explain       the plan when asked for, else null
 *   elapsed_ms    wall time
 *
 * JSON Lines prints one row object per line, YAML the document, CSV the
 * rows (lql_table_to_csv), RSS one item per row (lrs-lql-feed.c) and plain
 * text an aligned table.
 */

/**
 * lrs_lql_value_to_json:
 * @value: a value
 *
 * Returns: (transfer full): @value as JSON: Timestamps as ISO 8601 text,
 *   Durations in LQL's literal form ("1h30m")
 */
JsonNode *
lrs_lql_value_to_json(
	const LqlValue  *value
){
	JsonNode *node;

	if (value == NULL)
		return json_node_new(JSON_NODE_NULL);
	switch (lql_value_get_value_type(value)) {
	case LQL_VALUE_TYPE_BOOLEAN:
		node = json_node_new(JSON_NODE_VALUE);
		json_node_set_boolean(node, lql_value_get_boolean(value));
		return node;
	case LQL_VALUE_TYPE_INT:
		node = json_node_new(JSON_NODE_VALUE);
		json_node_set_int(node, lql_value_get_int(value));
		return node;
	case LQL_VALUE_TYPE_DOUBLE:
		node = json_node_new(JSON_NODE_VALUE);
		json_node_set_double(node, lql_value_get_double(value));
		return node;
	case LQL_VALUE_TYPE_STRING:
		node = json_node_new(JSON_NODE_VALUE);
		json_node_set_string(node, lql_value_get_string(value));
		return node;
	case LQL_VALUE_TYPE_TIMESTAMP: {
		g_autofree gchar *text = lql_timestamp_format_iso8601(lql_value_get_timestamp(value));

		node = json_node_new(JSON_NODE_VALUE);
		json_node_set_string(node, text);
		return node;
	}
	case LQL_VALUE_TYPE_DURATION: {
		g_autofree gchar *text = lql_duration_format(lql_value_get_duration(value));

		node = json_node_new(JSON_NODE_VALUE);
		json_node_set_string(node, text);
		return node;
	}
	case LQL_VALUE_TYPE_ARRAY: {
		GPtrArray *items = lql_value_get_array(value);
		JsonArray *array = json_array_sized_new(items->len);
		guint i;

		for (i = 0; i < items->len; i++)
			json_array_add_element(array, lrs_lql_value_to_json(g_ptr_array_index(items, i)));
		node = json_node_new(JSON_NODE_ARRAY);
		json_node_take_array(node, array);
		return node;
	}
	case LQL_VALUE_TYPE_RECORD: {
		LqlRecord *record = lql_value_get_record(value);
		JsonObject *object = json_object_new();
		guint i;

		for (i = 0; i < lql_record_get_n_fields(record); i++)
			json_object_set_member(object, lql_record_get_field_name(record, i),
			                       lrs_lql_value_to_json(lql_record_get_field_value(record, i)));
		node = json_node_new(JSON_NODE_OBJECT);
		json_node_take_object(node, object);
		return node;
	}
	case LQL_VALUE_TYPE_NULL:
	case LQL_VALUE_TYPE_ANY:
	default:
		return json_node_new(JSON_NODE_NULL);
	}
}

/* @table restricted to @fields, in that order; a reference to @table when
 * no fields are asked for. Unknown names are an error. */
static LqlTable *
project_table(
	LqlTable             *table,
	const gchar * const  *fields,
	GError              **error
){
	LqlTable *out;
	guint i;
	guint j;

	if (fields == NULL || fields[0] == NULL)
		return lql_table_ref(table);
	for (i = 0; fields[i] != NULL; i++) {
		if (!lql_table_has_column(table, fields[i])) {
			g_autoptr(GString) known = g_string_new(NULL);

			for (j = 0; j < lql_table_get_n_columns(table); j++)
				g_string_append_printf(known, "%s%s", j > 0 ? ", " : "",
				                       lql_column_get_name(lql_table_get_column(table, j)));
			g_set_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT,
			            "unknown field '%s' (the query's columns: %s)", fields[i], known->str);
			return NULL;
		}
	}
	out = lql_table_new();
	for (i = 0; fields[i] != NULL; i++)
		lql_table_add_column(out, fields[i], lql_column_get_column_type(lql_table_find_column(table, fields[i])));
	for (i = 0; i < lql_table_get_n_rows(table); i++) {
		LqlRecord *row = lql_table_get_row(table, i);
		LqlRecord *projected = lql_record_new();

		for (j = 0; fields[j] != NULL; j++) {
			LqlValue *value = lql_record_get(row, fields[j]);

			if (value != NULL)
				lql_record_set(projected, fields[j], value);
			else
				lql_record_take(projected, fields[j], lql_value_new_null());
		}
		lql_table_take_row(out, projected);
	}
	/* a chart (the chart command) still applies to the projected rows */
	lql_table_copy_presentation(out, table);
	return out;
}

static JsonNode *
row_to_json(
	LqlTable   *table,
	LqlRecord  *row
){
	JsonObject *object = json_object_new();
	JsonNode *node;
	guint i;

	/* the table's column order, so every row reads the same */
	for (i = 0; i < lql_table_get_n_columns(table); i++) {
		const gchar *name = lql_column_get_name(lql_table_get_column(table, i));

		json_object_set_member(object, name, lrs_lql_value_to_json(lql_record_get(row, name)));
	}
	node = json_node_new(JSON_NODE_OBJECT);
	json_node_take_object(node, object);
	return node;
}

/**
 * lrs_lql_result_to_json:
 * @self: a result
 * @text: (nullable): the query text that ran
 * @fields: (nullable) (array zero-terminated=1): columns to include, in order
 * @error: return location for a #GError (an unknown field)
 *
 * Returns: (transfer full) (nullable): the "libresearch.query/1" document
 */
JsonNode *
lrs_lql_result_to_json(
	const LrsLqlResult   *self,
	const gchar          *text,
	const gchar * const  *fields,
	GError              **error
){
	g_autoptr(JsonBuilder) b = json_builder_new();
	g_autoptr(LqlTable) empty = NULL;
	g_autoptr(LqlTable) table = NULL;
	g_autoptr(GPtrArray) statuses = NULL;
	guint i;

	g_return_val_if_fail(self != NULL, NULL);
	if (self->table == NULL)
		empty = lql_table_new();
	table = project_table(self->table != NULL ? self->table : empty, fields, error);
	if (table == NULL)
		return NULL;

	json_builder_begin_object(b);
	json_builder_set_member_name(b, "schema");
	json_builder_add_string_value(b, LRS_QUERY_SCHEMA);
	json_builder_set_member_name(b, "query");
	if (text != NULL)
		json_builder_add_string_value(b, text);
	else
		json_builder_add_null_value(b);

	/* columns and rows */
	json_builder_set_member_name(b, "columns");
	json_builder_begin_array(b);
	for (i = 0; i < lql_table_get_n_columns(table); i++) {
		LqlColumn *column = lql_table_get_column(table, i);

		json_builder_begin_object(b);
		json_builder_set_member_name(b, "name");
		json_builder_add_string_value(b, lql_column_get_name(column));
		json_builder_set_member_name(b, "type");
		json_builder_add_string_value(b, lql_value_type_to_string(lql_column_get_column_type(column)));
		json_builder_end_object(b);
	}
	json_builder_end_array(b);
	json_builder_set_member_name(b, "rows");
	json_builder_begin_array(b);
	for (i = 0; i < lql_table_get_n_rows(table); i++)
		json_builder_add_value(b, row_to_json(table, lql_table_get_row(table, i)));
	json_builder_end_array(b);

	/* what the searches did */
	statuses = lrs_lql_result_collect_statuses(self);
	json_builder_set_member_name(b, "engines");
	json_builder_begin_array(b);
	for (i = 0; i < statuses->len; i++)
		json_builder_add_value(b, lrs_engine_status_to_json(g_ptr_array_index(statuses, i)));
	json_builder_end_array(b);
	json_builder_set_member_name(b, "confidential");
	json_builder_add_boolean_value(b, self->confidential);
	json_builder_set_member_name(b, "warnings");
	json_builder_begin_array(b);
	for (i = 0; self->warnings != NULL && i < self->warnings->len; i++)
		json_builder_add_string_value(b, g_ptr_array_index(self->warnings, i));
	json_builder_end_array(b);
	json_builder_set_member_name(b, "explain");
	if (self->explain != NULL)
		json_builder_add_string_value(b, self->explain);
	else
		json_builder_add_null_value(b);
	json_builder_set_member_name(b, "elapsed_ms");
	json_builder_add_int_value(b, self->elapsed_ms);
	json_builder_end_object(b);
	return json_builder_get_root(b);
}

/* A JSON value back to an LQL value of the column's @type; Timestamps and
 * Durations come back from their text forms. */
static LqlValue *value_from_json(JsonNode *node, LqlValueType type);

/**
 * lrs_lql_value_from_json:
 * @node: (nullable): a JSON value
 * @type: the type wanted for scalars (%LQL_VALUE_TYPE_ANY to infer);
 *   Timestamps come from ISO 8601 text
 *
 * Objects become Records (members in order), arrays Arrays.
 *
 * Returns: (transfer full): the value; NULL for a JSON null
 */
LqlValue *
lrs_lql_value_from_json(
	JsonNode      *node,
	LqlValueType   type
){
	return value_from_json(node, type);
}

static LqlValue *
value_from_json(
	JsonNode      *node,
	LqlValueType   type
){
	if (node == NULL || JSON_NODE_HOLDS_NULL(node))
		return lql_value_new_null();
	if (JSON_NODE_HOLDS_ARRAY(node)) {
		JsonArray *array = json_node_get_array(node);
		g_autoptr(GPtrArray) items = g_ptr_array_new_with_free_func((GDestroyNotify)lql_value_unref);
		guint i;

		for (i = 0; i < json_array_get_length(array); i++)
			g_ptr_array_add(items, value_from_json(json_array_get_element(array, i), LQL_VALUE_TYPE_ANY));
		return lql_value_new_array(items);
	}
	if (JSON_NODE_HOLDS_OBJECT(node)) {
		JsonObject *object = json_node_get_object(node);
		g_autoptr(LqlRecord) record = lql_record_new();
		JsonObjectIter iter;
		const gchar *name;
		JsonNode *member;

		json_object_iter_init_ordered(&iter, object);
		while (json_object_iter_next_ordered(&iter, &name, &member))
			lql_record_take(record, name, value_from_json(member, LQL_VALUE_TYPE_ANY));
		return lql_value_new_record(record);
	}
	switch (json_node_get_value_type(node)) {
	case G_TYPE_BOOLEAN:
		return lql_value_new_boolean(json_node_get_boolean(node));
	case G_TYPE_INT64:
		if (type == LQL_VALUE_TYPE_DOUBLE)
			return lql_value_new_double((gdouble)json_node_get_int(node));
		return lql_value_new_int(json_node_get_int(node));
	case G_TYPE_DOUBLE:
		return lql_value_new_double(json_node_get_double(node));
	case G_TYPE_STRING: {
		const gchar *text = json_node_get_string(node);
		gint64 usec;

		if (type == LQL_VALUE_TYPE_TIMESTAMP && lql_timestamp_parse(text, &usec))
			return lql_value_new_timestamp(usec);
		return lql_value_new_string(text);
	}
	default:
		return lql_value_new_null();
	}
}

/**
 * lrs_lql_result_from_json:
 * @node: a "libresearch.query/1" document
 * @error: return location for a #GError
 *
 * Reads a query document back (the CLI's `--server` mode). Engine statuses
 * are not restored; the table, explain, confidential flag and elapsed time
 * are.
 *
 * Returns: (transfer full) (nullable): the result
 */
LrsLqlResult *
lrs_lql_result_from_json(
	JsonNode  *node,
	GError   **error
){
	g_autoptr(LrsLqlResult) self = NULL;
	JsonObject *root;
	JsonArray *columns;
	JsonArray *rows;
	guint i;
	guint j;

	if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node) ||
	    g_strcmp0(json_object_get_string_member_with_default(json_node_get_object(node), "schema", ""),
	              LRS_QUERY_SCHEMA) != 0) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_PARSE, "not a %s document", LRS_QUERY_SCHEMA);
		return NULL;
	}
	root = json_node_get_object(node);
	columns = json_object_has_member(root, "columns") ? json_object_get_array_member(root, "columns") : NULL;
	rows = json_object_has_member(root, "rows") ? json_object_get_array_member(root, "rows") : NULL;
	if (columns == NULL || rows == NULL) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_PARSE, "%s document without columns or rows", LRS_QUERY_SCHEMA);
		return NULL;
	}

	self = lrs_lql_result_new();
	self->table = lql_table_new();
	for (i = 0; i < json_array_get_length(columns); i++) {
		JsonObject *column = json_array_get_object_element(columns, i);
		LqlValueType type = LQL_VALUE_TYPE_ANY;

		if (column == NULL || !json_object_has_member(column, "name")) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_PARSE, "column %u has no name", i);
			return NULL;
		}
		(void)lql_value_type_from_string(json_object_get_string_member_with_default(column, "type", "Any"), &type);
		lql_table_add_column(self->table, json_object_get_string_member(column, "name"), type);
	}
	for (i = 0; i < json_array_get_length(rows); i++) {
		JsonObject *object = json_array_get_object_element(rows, i);
		LqlRecord *row;

		if (object == NULL) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_PARSE, "row %u is not an object", i);
			return NULL;
		}
		row = lql_record_new();
		for (j = 0; j < lql_table_get_n_columns(self->table); j++) {
			LqlColumn *column = lql_table_get_column(self->table, j);
			const gchar *name = lql_column_get_name(column);

			lql_record_take(row, name, value_from_json(json_object_get_member(object, name),
			                                           lql_column_get_column_type(column)));
		}
		lql_table_take_row(self->table, row);
	}
	if (json_object_has_member(root, "explain") && !json_object_get_null_member(root, "explain"))
		self->explain = g_strdup(json_object_get_string_member(root, "explain"));
	self->confidential = json_object_get_boolean_member_with_default(root, "confidential", FALSE);
	self->elapsed_ms = json_object_get_int_member_with_default(root, "elapsed_ms", 0);
	if (json_object_has_member(root, "warnings") && JSON_NODE_HOLDS_ARRAY(json_object_get_member(root, "warnings"))) {
		JsonArray *warnings = json_object_get_array_member(root, "warnings");
		guint w;

		for (w = 0; w < json_array_get_length(warnings); w++) {
			JsonNode *item = json_array_get_element(warnings, w);

			if (JSON_NODE_HOLDS_VALUE(item) && json_node_get_value_type(item) == G_TYPE_STRING)
				g_ptr_array_add(self->warnings, g_strdup(json_node_get_string(item)));
		}
	}
	return g_steal_pointer(&self);
}

/**
 * lrs_serialize_table:
 * @self: a result
 * @text: (nullable): the query text that ran
 * @format: the output format
 * @fields: (nullable) (array zero-terminated=1): columns to print, in order
 * @error: return location for a #GError
 *
 * Renders an LQL result. Plain text is an aligned table (or the plan, for
 * an explain), CSV is RFC 4180 with a header row, JSON Lines one row object
 * per line, JSON/YAML the "libresearch.query/1" document, and RSS a
 * channel with one item per row (lrs_lql_result_to_rss()).
 *
 * Returns: (transfer full) (nullable): the text
 */
gchar *
lrs_serialize_table(
	const LrsLqlResult   *self,
	const gchar          *text,
	LrsOutputFormat       format,
	const gchar * const  *fields,
	GError              **error
){
	g_autoptr(LqlTable) empty = NULL;
	g_autoptr(LqlTable) table = NULL;
	guint i;

	g_return_val_if_fail(self != NULL, NULL);
	switch (format) {
	case LRS_OUTPUT_FORMAT_JSON:
	case LRS_OUTPUT_FORMAT_YAML: {
		g_autoptr(JsonNode) node = lrs_lql_result_to_json(self, text, fields, error);
		g_autofree gchar *out = NULL;

		if (node == NULL)
			return NULL;
		if (format == LRS_OUTPUT_FORMAT_YAML)
			return lrs_json_to_yaml(node);
		out = lrs_json_to_string(node, TRUE);
		return g_strconcat(out, "\n", NULL);
	}
	case LRS_OUTPUT_FORMAT_RSS: {
		/* every row an item (lrs-lql-feed.c); @fields narrows the rows first */
		g_autoptr(LrsLqlResult) narrowed = NULL;
		g_autofree gchar *title = g_strdup_printf("libresearch: %s", text != NULL ? text : "query");

		if (self->table == NULL || fields == NULL || fields[0] == NULL)
			return lrs_lql_result_to_rss(self, title, NULL, NULL, NULL);
		narrowed = lrs_lql_result_new();
		narrowed->table = project_table(self->table, fields, error);
		if (narrowed->table == NULL)
			return NULL;
		return lrs_lql_result_to_rss(narrowed, title, NULL, NULL, NULL);
	}
	default:
		break;
	}

	if (self->table == NULL)
		empty = lql_table_new();
	table = project_table(self->table != NULL ? self->table : empty, fields, error);
	if (table == NULL)
		return NULL;
	switch (format) {
	case LRS_OUTPUT_FORMAT_JSONL: {
		GString *out = g_string_new(NULL);

		for (i = 0; i < lql_table_get_n_rows(table); i++) {
			g_autoptr(JsonNode) node = row_to_json(table, lql_table_get_row(table, i));
			g_autofree gchar *line = lrs_json_to_string(node, FALSE);

			g_string_append(out, line);
			g_string_append_c(out, '\n');
		}
		return g_string_free(out, FALSE);
	}
	case LRS_OUTPUT_FORMAT_CSV:
		return lql_table_to_csv(table);
	case LRS_OUTPUT_FORMAT_PLAIN:
	default: {
		GString *out = g_string_new(NULL);

		if (self->explain != NULL) {
			g_string_append(out, self->explain);
			if (out->len > 0 && out->str[out->len - 1] != '\n')
				g_string_append_c(out, '\n');
			if (lql_table_get_n_columns(table) == 0)
				return g_string_free(out, FALSE);
		}
		if (lql_table_get_n_rows(table) == 0) {
			g_string_append(out, "(no rows)\n");
		} else {
			g_autofree gchar *rendered = lql_table_to_text(table);

			g_string_append(out, rendered);
		}
		return g_string_free(out, FALSE);
	}
	}
}
