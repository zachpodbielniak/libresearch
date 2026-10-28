/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-json-path.c - a small dotted path language over json-glib nodes */

#include "core/lrs-json-path.h"

#include <string.h>

/*
 * Path syntax, deliberately tiny:
 *
 *   ""  or "$"         the root itself
 *   a.b.c              object members
 *   items[0].name      array index (negative counts from the end)
 *   a.*                every member value of an object, or every element
 *                      of an array (only meaningful for selection)
 *
 * Member names containing '.' or '[' are not addressable; no engine needs
 * them.
 */

/* Applies one segment ("name", "name[3]", "[0]" or "*") to @node and
 * appends the matches to @out. */
static void
step(
	JsonNode     *node,
	const gchar  *segment,
	GPtrArray    *out
){
	g_autofree gchar *name = NULL;
	const gchar *bracket;
	JsonNode *current;

	if (node == NULL)
		return;

	if (strcmp(segment, "*") == 0) {
		if (JSON_NODE_HOLDS_ARRAY(node)) {
			JsonArray *array = json_node_get_array(node);
			guint i;

			for (i = 0; i < json_array_get_length(array); i++)
				g_ptr_array_add(out, json_array_get_element(array, i));
		} else if (JSON_NODE_HOLDS_OBJECT(node)) {
			GList *values = json_object_get_values(json_node_get_object(node));
			GList *l;

			for (l = values; l != NULL; l = l->next)
				g_ptr_array_add(out, l->data);
			g_list_free(values);
		}
		return;
	}

	bracket = strchr(segment, '[');
	name = bracket != NULL ? g_strndup(segment, (gsize)(bracket - segment)) : g_strdup(segment);
	current = node;
	if (name[0] != '\0') {
		if (!JSON_NODE_HOLDS_OBJECT(current) ||
		    !json_object_has_member(json_node_get_object(current), name))
			return;
		current = json_object_get_member(json_node_get_object(current), name);
	}
	while (bracket != NULL) {
		JsonArray *array;
		gint64 index;
		gchar *end;
		guint length;

		if (!JSON_NODE_HOLDS_ARRAY(current))
			return;
		array = json_node_get_array(current);
		length = json_array_get_length(array);
		index = g_ascii_strtoll(bracket + 1, &end, 10);
		if (end == bracket + 1 || *end != ']')
			return;
		if (index < 0)
			index += length;
		if (index < 0 || index >= (gint64)length)
			return;
		current = json_array_get_element(array, (guint)index);
		bracket = strchr(end, '[');
	}
	g_ptr_array_add(out, current);
}

/**
 * lrs_json_path_select:
 * @root: a JSON node
 * @path: a path, possibly with "*" segments
 *
 * Returns: (transfer container) (element-type JsonNode): every node the
 *   path matches; the nodes are owned by @root
 */
GPtrArray *
lrs_json_path_select(
	JsonNode     *root,
	const gchar  *path
){
	g_auto(GStrv) segments = NULL;
	GPtrArray *current;
	guint i;
	guint j;

	current = g_ptr_array_new();
	if (root == NULL)
		return current;
	g_ptr_array_add(current, root);
	if (path == NULL || path[0] == '\0' || strcmp(path, "$") == 0)
		return current;

	segments = g_strsplit(g_str_has_prefix(path, "$.") ? path + 2 : path, ".", -1);
	for (i = 0; segments[i] != NULL; i++) {
		GPtrArray *next = g_ptr_array_new();

		if (segments[i][0] == '\0') {
			g_ptr_array_unref(next);
			continue;
		}
		for (j = 0; j < current->len; j++)
			step(g_ptr_array_index(current, j), segments[i], next);
		g_ptr_array_unref(current);
		current = next;
	}
	return current;
}

/**
 * lrs_json_path_lookup:
 * @root: a JSON node
 * @path: a path
 *
 * Returns: (transfer none) (nullable): the first match, or %NULL
 */
JsonNode *
lrs_json_path_lookup(
	JsonNode     *root,
	const gchar  *path
){
	g_autoptr(GPtrArray) matches = lrs_json_path_select(root, path);

	return matches->len > 0 ? g_ptr_array_index(matches, 0) : NULL;
}

/**
 * lrs_json_node_to_text:
 * @node: (nullable): a JSON node
 *
 * Converts a scalar to text: strings as-is, integers in decimal, doubles
 * in the shortest round-trip form (integral doubles without a fraction),
 * booleans as true/false. Null, objects and arrays give %NULL, except an
 * array of scalars, which is joined with ", ".
 *
 * Returns: (transfer full) (nullable): the text
 */
gchar *
lrs_json_node_to_text(
	JsonNode  *node
){
	if (node == NULL || JSON_NODE_HOLDS_NULL(node) || JSON_NODE_HOLDS_OBJECT(node))
		return NULL;
	if (JSON_NODE_HOLDS_ARRAY(node)) {
		JsonArray *array = json_node_get_array(node);
		g_autoptr(GString) out = g_string_new(NULL);
		guint i;

		for (i = 0; i < json_array_get_length(array); i++) {
			g_autofree gchar *item = lrs_json_node_to_text(json_array_get_element(array, i));

			if (item == NULL || item[0] == '\0')
				continue;
			if (out->len > 0)
				g_string_append(out, ", ");
			g_string_append(out, item);
		}
		return out->len > 0 ? g_string_free(g_steal_pointer(&out), FALSE) : NULL;
	}
	switch (json_node_get_value_type(node)) {
	case G_TYPE_STRING:
		return g_strdup(json_node_get_string(node));
	case G_TYPE_INT64:
		return g_strdup_printf("%" G_GINT64_FORMAT, json_node_get_int(node));
	case G_TYPE_DOUBLE: {
		gdouble d = json_node_get_double(node);
		gchar buf[G_ASCII_DTOSTR_BUF_SIZE];

		if (d == (gdouble)(gint64)d && d > -1e15 && d < 1e15)
			return g_strdup_printf("%" G_GINT64_FORMAT, (gint64)d);
		return g_strdup(g_ascii_dtostr(buf, sizeof buf, d));
	}
	case G_TYPE_BOOLEAN:
		return g_strdup(json_node_get_boolean(node) ? "true" : "false");
	default:
		return NULL;
	}
}

/**
 * lrs_json_path_get_text:
 * @root: a JSON node
 * @path: a path
 *
 * Returns: (transfer full) (nullable): lrs_json_node_to_text() of the
 *   first match
 */
gchar *
lrs_json_path_get_text(
	JsonNode     *root,
	const gchar  *path
){
	return lrs_json_node_to_text(lrs_json_path_lookup(root, path));
}
