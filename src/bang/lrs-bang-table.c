/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-bang-table.c - "!w query" shortcuts */

#include "lrs-error.h"
#include "bang/lrs-bang-table.h"
#include "core/lrs-template.h"
#include "core/lrs-url.h"

#include <string.h>

G_DEFINE_BOXED_TYPE(LrsBang, lrs_bang, lrs_bang_copy, lrs_bang_free)

/**
 * lrs_bang_copy:
 * @self: a #LrsBang
 *
 * Returns: (transfer full): a deep copy
 */
LrsBang *
lrs_bang_copy(
	const LrsBang  *self
){
	LrsBang *copy;

	g_return_val_if_fail(self != NULL, NULL);
	copy = g_new0(LrsBang, 1);
	copy->trigger = g_strdup(self->trigger);
	copy->name = g_strdup(self->name);
	copy->url = g_strdup(self->url);
	copy->category = self->category;
	copy->engines = g_strdupv(self->engines);
	return copy;
}

/**
 * lrs_bang_free:
 * @self: (transfer full): a #LrsBang
 *
 * Frees a bang.
 */
void
lrs_bang_free(
	LrsBang  *self
){
	if (self == NULL)
		return;
	g_free(self->trigger);
	g_free(self->name);
	g_free(self->url);
	g_strfreev(self->engines);
	g_free(self);
}

struct _LrsBangTable
{
	GObject      parent_instance;

	GHashTable  *bangs;   /* trigger -> LrsBang */
};

G_DEFINE_FINAL_TYPE(LrsBangTable, lrs_bang_table, G_TYPE_OBJECT)

static void
lrs_bang_table_finalize(GObject *object)
{
	g_hash_table_unref(LRS_BANG_TABLE(object)->bangs);
	G_OBJECT_CLASS(lrs_bang_table_parent_class)->finalize(object);
}

static void
lrs_bang_table_class_init(LrsBangTableClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = lrs_bang_table_finalize;
}

static void
lrs_bang_table_init(LrsBangTable *self)
{
	self->bangs = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                    (GDestroyNotify)lrs_bang_free);
}

/**
 * lrs_bang_table_new:
 *
 * Returns: (transfer full): an empty table
 */
LrsBangTable *
lrs_bang_table_new(void)
{
	return g_object_new(LRS_TYPE_BANG_TABLE, NULL);
}

static gboolean
trigger_is_valid(
	const gchar  *trigger
){
	const gchar *p;

	if (trigger == NULL || trigger[0] == '\0' || strlen(trigger) > 32)
		return FALSE;
	for (p = trigger; *p != '\0'; p++) {
		if (!g_ascii_isalnum(*p) && *p != '-' && *p != '_' && *p != '.')
			return FALSE;
	}
	return TRUE;
}

/**
 * lrs_bang_table_load_sequence: (skip)
 * @self: a #LrsBangTable
 * @bangs: a list of {trigger, name, url | category/engines} mappings
 * @source: name for diagnostics
 * @error: return location for a #GError
 *
 * Later definitions of a trigger replace earlier ones, so user bangs
 * override the built-in list. The whole list is validated before any
 * entry is added.
 *
 * Returns: %TRUE on success
 */
gboolean
lrs_bang_table_load_sequence(
	LrsBangTable  *self,
	YamlSequence  *bangs,
	const gchar   *source,
	GError       **error
){
	g_autoptr(GPtrArray) staged = NULL;
	guint i;

	g_return_val_if_fail(LRS_IS_BANG_TABLE(self), FALSE);
	if (bangs == NULL)
		return TRUE;

	staged = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_bang_free);
	for (i = 0; i < yaml_sequence_get_length(bangs); i++) {
		YamlMapping *map = yaml_sequence_get_mapping_element(bangs, i);
		LrsBang *bang;
		const gchar *trigger;
		const gchar *category;
		YamlNode *engines;
		LrsCategory parsed;

		if (map == NULL) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "%s: bangs[%u] must be a mapping",
			            source, i);
			return FALSE;
		}
		trigger = yaml_mapping_get_string_member(map, "trigger");
		if (!trigger_is_valid(trigger)) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "%s: bangs[%u]: trigger must be 1-32 of [A-Za-z0-9._-]", source, i);
			return FALSE;
		}
		bang = g_new0(LrsBang, 1);
		g_ptr_array_add(staged, bang);
		bang->trigger = g_ascii_strdown(trigger, -1);
		bang->name = g_strdup(yaml_mapping_get_string_member(map, "name"));
		if (bang->name == NULL)
			bang->name = g_strdup(bang->trigger);
		bang->url = g_strdup(yaml_mapping_get_string_member(map, "url"));
		bang->category = -1;

		category = yaml_mapping_get_string_member(map, "category");
		if (category != NULL) {
			if (!lrs_category_from_string(category, &parsed)) {
				g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "%s: bang !%s: unknown category '%s'",
				            source, bang->trigger, category);
				return FALSE;
			}
			bang->category = (gint)parsed;
		}
		engines = yaml_mapping_get_member(map, "engines");
		if (engines != NULL && yaml_node_get_node_type(engines) == YAML_NODE_SEQUENCE) {
			YamlSequence *seq = yaml_node_get_sequence(engines);
			GPtrArray *ids = g_ptr_array_new();
			guint j;

			for (j = 0; j < yaml_sequence_get_length(seq); j++) {
				const gchar *id = yaml_sequence_get_string_element(seq, j);

				if (id != NULL)
					g_ptr_array_add(ids, g_strdup(id));
			}
			g_ptr_array_add(ids, NULL);
			bang->engines = (gchar **)g_ptr_array_free(ids, FALSE);
		} else if (engines != NULL && yaml_node_get_node_type(engines) != YAML_NODE_NULL) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "%s: bang !%s: engines must be a list",
			            source, bang->trigger);
			return FALSE;
		}

		if (bang->url == NULL && bang->category < 0 && bang->engines == NULL) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "%s: bang !%s needs a url, a category or engines", source, bang->trigger);
			return FALSE;
		}
		if (bang->url != NULL) {
			g_autofree gchar *probe = NULL;

			if (!lrs_template_validate(bang->url, error))
				return FALSE;
			probe = lrs_bang_build_url(bang, "probe");
			if (!lrs_url_is_http(probe)) {
				g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
				            "%s: bang !%s: url must be an http(s) template", source, bang->trigger);
				return FALSE;
			}
		}
	}

	for (i = 0; i < staged->len; i++) {
		LrsBang *bang = g_ptr_array_index(staged, i);

		g_hash_table_replace(self->bangs, g_strdup(bang->trigger), lrs_bang_copy(bang));
	}
	return TRUE;
}

/**
 * lrs_bang_table_load_data:
 * @self: a #LrsBangTable
 * @yaml: YAML text: a list of bangs, or a mapping with a "bangs" list
 * @length: length or -1
 * @source: name for diagnostics
 * @error: return location for a #GError
 *
 * Returns: %TRUE on success
 */
gboolean
lrs_bang_table_load_data(
	LrsBangTable  *self,
	const gchar   *yaml,
	gssize         length,
	const gchar   *source,
	GError       **error
){
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) local = NULL;
	YamlNode *root;

	g_return_val_if_fail(LRS_IS_BANG_TABLE(self), FALSE);
	if (!yaml_parser_load_from_data(parser, yaml, length, &local)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "%s: %s", source, local->message);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	if (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING)
		root = yaml_mapping_get_member(yaml_node_get_mapping(root), "bangs");
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_SEQUENCE) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "%s: expected a list of bangs", source);
		return FALSE;
	}
	return lrs_bang_table_load_sequence(self, yaml_node_get_sequence(root), source, error);
}

/**
 * lrs_bang_table_lookup:
 * @self: a #LrsBangTable
 * @trigger: a trigger, with or without the leading "!"
 *
 * Returns: (transfer none) (nullable): the bang
 */
const LrsBang *
lrs_bang_table_lookup(
	LrsBangTable  *self,
	const gchar   *trigger
){
	g_autofree gchar *lower = NULL;

	g_return_val_if_fail(LRS_IS_BANG_TABLE(self), NULL);
	if (trigger == NULL)
		return NULL;
	if (trigger[0] == '!')
		trigger++;
	lower = g_ascii_strdown(trigger, -1);
	return g_hash_table_lookup(self->bangs, lower);
}

static gint
compare_bangs(
	gconstpointer  a,
	gconstpointer  b
){
	return g_strcmp0((*(LrsBang * const *)a)->trigger, (*(LrsBang * const *)b)->trigger);
}

/**
 * lrs_bang_table_list:
 * @self: a #LrsBangTable
 *
 * Returns: (transfer container) (element-type LrsBang): every bang,
 *   sorted by trigger; the elements are owned by the table
 */
GPtrArray *
lrs_bang_table_list(
	LrsBangTable  *self
){
	GPtrArray *out;
	GHashTableIter iter;
	gpointer value;

	g_return_val_if_fail(LRS_IS_BANG_TABLE(self), NULL);
	out = g_ptr_array_new();
	g_hash_table_iter_init(&iter, self->bangs);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		g_ptr_array_add(out, value);
	g_ptr_array_sort(out, compare_bangs);
	return out;
}

/**
 * lrs_bang_table_extract:
 * @self: a #LrsBangTable
 * @text: the query as typed
 * @out_remaining: (out) (transfer full): the query without the bang
 * @out_lucky: (out) (optional): set when the query contained a lone "!"
 *   ("I'm feeling lucky": go to the first result)
 *
 * Finds the first known "!trigger" token anywhere in the query (leading
 * and trailing positions are both common), removes it and returns the
 * bang. Unknown "!words" are left in the query untouched.
 *
 * Returns: (transfer none) (nullable): the bang, or %NULL
 */
const LrsBang *
lrs_bang_table_extract(
	LrsBangTable  *self,
	const gchar   *text,
	gchar        **out_remaining,
	gboolean      *out_lucky
){
	g_auto(GStrv) tokens = NULL;
	g_autoptr(GString) rest = NULL;
	const LrsBang *found;
	gboolean lucky;
	guint i;

	g_return_val_if_fail(LRS_IS_BANG_TABLE(self), NULL);
	g_return_val_if_fail(out_remaining != NULL, NULL);

	tokens = g_strsplit_set(text != NULL ? text : "", " \t\n", -1);
	rest = g_string_new(NULL);
	found = NULL;
	lucky = FALSE;
	for (i = 0; tokens[i] != NULL; i++) {
		const LrsBang *bang;

		if (tokens[i][0] == '\0')
			continue;
		if (strcmp(tokens[i], "!") == 0 && !lucky) {
			lucky = TRUE;
			continue;
		}
		if (found == NULL && tokens[i][0] == '!' &&
		    (bang = lrs_bang_table_lookup(self, tokens[i] + 1)) != NULL) {
			found = bang;
			continue;
		}
		if (rest->len > 0)
			g_string_append_c(rest, ' ');
		g_string_append(rest, tokens[i]);
	}
	if (found == NULL && !lucky) {
		*out_remaining = g_strdup(text != NULL ? text : "");
	} else {
		*out_remaining = g_string_free(g_steal_pointer(&rest), FALSE);
	}
	if (out_lucky != NULL)
		*out_lucky = lucky;
	return found;
}

static gchar *
lookup_bang_query(
	const gchar  *name,
	gpointer      user_data
){
	if (g_strcmp0(name, "query") == 0)
		return g_uri_escape_string((const gchar *)user_data, NULL, FALSE);
	if (g_strcmp0(name, "query_raw") == 0)
		return g_strdup((const gchar *)user_data);
	return NULL;
}

/**
 * lrs_bang_build_url:
 * @bang: a redirecting bang
 * @query: the remaining query text
 *
 * Returns: (transfer full) (nullable): the redirect URL, %NULL for a bang
 *   without a url
 */
gchar *
lrs_bang_build_url(
	const LrsBang  *bang,
	const gchar    *query
){
	g_return_val_if_fail(bang != NULL, NULL);
	if (bang->url == NULL)
		return NULL;
	return lrs_template_render(bang->url, lookup_bang_query, (gpointer)(query != NULL ? query : ""),
	                           NULL);
}
