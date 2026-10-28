/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-lens.c - per-domain block, boost and rewrite rules */

#include "lrs-error.h"
#include "lens/lrs-lens.h"
#include "core/lrs-url.h"
#include "model/lrs-model.h"

#include <string.h>

/*
 * A lens reshapes results by domain. A domain rule matches the domain and
 * every subdomain ("example.org" matches "docs.example.org"). The most
 * specific matching rule wins for boosts and rewrites. Blocks are absolute.
 */

struct _LrsLens
{
	GObject      parent_instance;

	GHashTable  *blocked;    /* domain set */
	GHashTable  *boosts;     /* domain -> gdouble* */
	GHashTable  *rewrites;   /* domain -> replacement host */
};

G_DEFINE_FINAL_TYPE(LrsLens, lrs_lens, G_TYPE_OBJECT)

static void
lrs_lens_finalize(GObject *object)
{
	LrsLens *self = LRS_LENS(object);

	g_hash_table_unref(self->blocked);
	g_hash_table_unref(self->boosts);
	g_hash_table_unref(self->rewrites);
	G_OBJECT_CLASS(lrs_lens_parent_class)->finalize(object);
}

static void
lrs_lens_class_init(LrsLensClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = lrs_lens_finalize;
}

static void
lrs_lens_init(LrsLens *self)
{
	self->blocked = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	self->boosts = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	self->rewrites = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
}

/**
 * lrs_lens_new:
 *
 * Returns: (transfer full): an empty lens
 */
LrsLens *
lrs_lens_new(void)
{
	return g_object_new(LRS_TYPE_LENS, NULL);
}

/**
 * lrs_lens_normalize_domain:
 * @domain: a domain as a user typed it ("*.Example.org", "www.example.org",
 *   or even "https://example.org/path")
 *
 * Returns: (transfer full) (nullable): the bare lowercase domain, or %NULL
 *   if nothing usable remains
 */
gchar *
lrs_lens_normalize_domain(
	const gchar  *domain
){
	g_autofree gchar *work = NULL;
	gchar *p;
	gsize len;

	if (domain == NULL)
		return NULL;
	work = g_strstrip(g_ascii_strdown(domain, -1));
	if (strstr(work, "://") != NULL) {
		gchar *host = lrs_url_get_host(work);

		g_free(work);
		work = host;
		if (work == NULL)
			return NULL;
	}
	p = work;
	if (g_str_has_prefix(p, "*."))
		p += 2;
	if (g_str_has_prefix(p, "www."))
		p += 4;
	len = strlen(p);
	while (len > 0 && (p[len - 1] == '.' || p[len - 1] == '/'))
		p[--len] = '\0';
	if (len == 0 || strchr(p, '.') == NULL || strpbrk(p, " /?#@") != NULL)
		return NULL;
	return g_strdup(p);
}

/**
 * lrs_lens_add_block:
 * @self: a #LrsLens
 * @domain: a domain
 *
 * Returns: %TRUE if @domain was valid
 */
gboolean
lrs_lens_add_block(
	LrsLens      *self,
	const gchar  *domain
){
	gchar *normalized;

	g_return_val_if_fail(LRS_IS_LENS(self), FALSE);
	normalized = lrs_lens_normalize_domain(domain);
	if (normalized == NULL)
		return FALSE;
	g_hash_table_add(self->blocked, normalized);
	return TRUE;
}

/**
 * lrs_lens_add_boost:
 * @self: a #LrsLens
 * @domain: a domain
 * @factor: score multiplier, 0 < factor <= 10
 *
 * Returns: %TRUE if both arguments were valid
 */
gboolean
lrs_lens_add_boost(
	LrsLens      *self,
	const gchar  *domain,
	gdouble       factor
){
	gchar *normalized;
	gdouble *value;

	g_return_val_if_fail(LRS_IS_LENS(self), FALSE);
	if (!(factor > 0.0 && factor <= 10.0))
		return FALSE;
	normalized = lrs_lens_normalize_domain(domain);
	if (normalized == NULL)
		return FALSE;
	value = g_new(gdouble, 1);
	*value = factor;
	g_hash_table_replace(self->boosts, normalized, value);
	return TRUE;
}

/**
 * lrs_lens_add_rewrite:
 * @self: a #LrsLens
 * @domain: the domain to rewrite
 * @replacement: the host to use instead (e.g. "old.reddit.com")
 *
 * Returns: %TRUE if both arguments were valid
 */
gboolean
lrs_lens_add_rewrite(
	LrsLens      *self,
	const gchar  *domain,
	const gchar  *replacement
){
	gchar *normalized;
	gchar *target;

	g_return_val_if_fail(LRS_IS_LENS(self), FALSE);
	normalized = lrs_lens_normalize_domain(domain);
	if (normalized == NULL || replacement == NULL || replacement[0] == '\0' ||
	    strpbrk(replacement, " /?#@") != NULL) {
		g_free(normalized);
		return FALSE;
	}
	target = g_ascii_strdown(replacement, -1);
	g_hash_table_replace(self->rewrites, normalized, target);
	return TRUE;
}

/**
 * lrs_lens_load_mapping: (skip)
 * @self: a #LrsLens
 * @mapping: (nullable): a lenses mapping: block (list), boost (map),
 *   rewrite (map)
 * @error: return location for a #GError
 *
 * Returns: %TRUE if every rule was valid
 */
gboolean
lrs_lens_load_mapping(
	LrsLens      *self,
	YamlMapping  *mapping,
	GError      **error
){
	YamlSequence *block;
	YamlMapping *boost;
	YamlMapping *rewrite;
	guint i;

	g_return_val_if_fail(LRS_IS_LENS(self), FALSE);
	if (mapping == NULL)
		return TRUE;

	for (i = 0; i < yaml_mapping_get_size(mapping); i++) {
		const gchar *key = yaml_mapping_get_key(mapping, i);

		if (g_strcmp0(key, "block") != 0 && g_strcmp0(key, "boost") != 0 &&
		    g_strcmp0(key, "rewrite") != 0) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "lenses: unknown key '%s' (block, boost, rewrite)", key);
			return FALSE;
		}
	}

	block = yaml_mapping_get_sequence_member(mapping, "block");
	if (yaml_mapping_has_member(mapping, "block") && block == NULL) {
		g_set_error_literal(error, LRS_ERROR, LRS_ERROR_CONFIG, "lenses.block must be a list");
		return FALSE;
	}
	for (i = 0; block != NULL && i < yaml_sequence_get_length(block); i++) {
		const gchar *domain = yaml_sequence_get_string_element(block, i);

		if (!lrs_lens_add_block(self, domain)) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "lenses.block[%u]: invalid domain", i);
			return FALSE;
		}
	}

	boost = yaml_mapping_get_mapping_member(mapping, "boost");
	if (yaml_mapping_has_member(mapping, "boost") && boost == NULL) {
		g_set_error_literal(error, LRS_ERROR, LRS_ERROR_CONFIG, "lenses.boost must be a mapping");
		return FALSE;
	}
	for (i = 0; boost != NULL && i < yaml_mapping_get_size(boost); i++) {
		YamlNode *value = yaml_mapping_get_value(boost, i);
		const gchar *text = yaml_node_get_node_type(value) == YAML_NODE_SCALAR ?
			yaml_node_get_scalar(value) : NULL;
		gchar *end = NULL;
		gdouble factor = text != NULL ? g_ascii_strtod(text, &end) : 0.0;

		if (text == NULL || end == text || *end != '\0' ||
		    !lrs_lens_add_boost(self, yaml_mapping_get_key(boost, i), factor)) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "lenses.boost.%s: expected a factor in (0, 10]",
			            yaml_mapping_get_key(boost, i));
			return FALSE;
		}
	}

	rewrite = yaml_mapping_get_mapping_member(mapping, "rewrite");
	if (yaml_mapping_has_member(mapping, "rewrite") && rewrite == NULL) {
		g_set_error_literal(error, LRS_ERROR, LRS_ERROR_CONFIG, "lenses.rewrite must be a mapping");
		return FALSE;
	}
	for (i = 0; rewrite != NULL && i < yaml_mapping_get_size(rewrite); i++) {
		YamlNode *value = yaml_mapping_get_value(rewrite, i);

		if (yaml_node_get_node_type(value) != YAML_NODE_SCALAR ||
		    !lrs_lens_add_rewrite(self, yaml_mapping_get_key(rewrite, i),
		                          yaml_node_get_scalar(value))) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "lenses.rewrite.%s: expected a host name", yaml_mapping_get_key(rewrite, i));
			return FALSE;
		}
	}
	return TRUE;
}

/**
 * lrs_lens_copy:
 * @self: a #LrsLens
 *
 * Returns: (transfer full): an independent copy, to which per-request
 *   rules can be added
 */
LrsLens *
lrs_lens_copy(
	LrsLens  *self
){
	LrsLens *copy;
	GHashTableIter iter;
	gpointer key;
	gpointer value;

	g_return_val_if_fail(LRS_IS_LENS(self), NULL);
	copy = lrs_lens_new();
	g_hash_table_iter_init(&iter, self->blocked);
	while (g_hash_table_iter_next(&iter, &key, NULL))
		g_hash_table_add(copy->blocked, g_strdup(key));
	g_hash_table_iter_init(&iter, self->boosts);
	while (g_hash_table_iter_next(&iter, &key, &value))
		g_hash_table_insert(copy->boosts, g_strdup(key), g_memdup2(value, sizeof(gdouble)));
	g_hash_table_iter_init(&iter, self->rewrites);
	while (g_hash_table_iter_next(&iter, &key, &value))
		g_hash_table_insert(copy->rewrites, g_strdup(key), g_strdup(value));
	return copy;
}

/*
 * Walks @host and its parent domains ("a.b.example.org", "b.example.org",
 * "example.org", ...) and returns the first that is a key of @table, so the
 * most specific rule wins.
 */
static const gchar *
match_domain(
	GHashTable   *table,
	const gchar  *host
){
	const gchar *p;

	if (host == NULL)
		return NULL;
	if (g_str_has_prefix(host, "www."))
		host += 4;
	for (p = host; p != NULL; ) {
		if (g_hash_table_contains(table, p))
			return p;
		p = strchr(p, '.');
		if (p != NULL)
			p++;
	}
	return NULL;
}

/**
 * lrs_lens_is_blocked:
 * @self: a #LrsLens
 * @url: a result URL
 *
 * Returns: %TRUE if the URL's host is blocked
 */
gboolean
lrs_lens_is_blocked(
	LrsLens      *self,
	const gchar  *url
){
	g_autofree gchar *host = NULL;

	g_return_val_if_fail(LRS_IS_LENS(self), FALSE);
	host = lrs_url_get_host(url);
	return match_domain(self->blocked, host) != NULL;
}

/**
 * lrs_lens_get_boost:
 * @self: a #LrsLens
 * @url: a result URL
 *
 * Returns: the score multiplier (1.0 when no rule matches)
 */
gdouble
lrs_lens_get_boost(
	LrsLens      *self,
	const gchar  *url
){
	g_autofree gchar *host = NULL;
	const gchar *domain;

	g_return_val_if_fail(LRS_IS_LENS(self), 1.0);
	host = lrs_url_get_host(url);
	domain = match_domain(self->boosts, host);
	return domain != NULL ? *(gdouble *)g_hash_table_lookup(self->boosts, domain) : 1.0;
}

/**
 * lrs_lens_rewrite_url:
 * @self: a #LrsLens
 * @url: a result URL
 *
 * Only an exact domain or "www." match is rewritten: rewriting
 * "reddit.com" must not turn "old.reddit.com" or "i.reddit.com" into
 * something else.
 *
 * Returns: (transfer full) (nullable): the rewritten URL, or %NULL if no
 *   rule applies
 */
gchar *
lrs_lens_rewrite_url(
	LrsLens      *self,
	const gchar  *url
){
	g_autofree gchar *host = NULL;
	const gchar *bare;
	const gchar *target;

	g_return_val_if_fail(LRS_IS_LENS(self), NULL);
	host = lrs_url_get_host(url);
	if (host == NULL)
		return NULL;
	bare = g_str_has_prefix(host, "www.") ? host + 4 : host;
	target = g_hash_table_lookup(self->rewrites, bare);
	if (target == NULL || g_strcmp0(target, host) == 0)
		return NULL;
	return lrs_url_replace_host(url, target);
}

/**
 * lrs_lens_apply:
 * @self: a #LrsLens
 * @results: (element-type LrsResult): results to filter in place
 *
 * Removes blocked results, rewrites hosts and multiplies scores by boosts.
 * Rewritten results get a fresh normalized URL.
 *
 * Returns: the number of results removed
 */
guint
lrs_lens_apply(
	LrsLens    *self,
	GPtrArray  *results
){
	guint removed;
	guint i;

	g_return_val_if_fail(LRS_IS_LENS(self), 0);

	removed = 0;
	for (i = 0; i < results->len; ) {
		LrsResult *result = g_ptr_array_index(results, i);
		gchar *rewritten;

		if (lrs_lens_is_blocked(self, result->url)) {
			g_ptr_array_remove_index(results, i);
			removed++;
			continue;
		}
		rewritten = lrs_lens_rewrite_url(self, result->url);
		if (rewritten != NULL) {
			g_free(result->url);
			result->url = rewritten;
			g_free(result->normalized_url);
			result->normalized_url = lrs_url_normalize(rewritten);
		}
		result->score *= lrs_lens_get_boost(self, result->url);
		i++;
	}
	return removed;
}

/**
 * lrs_lens_get_blocked:
 * @self: a #LrsLens
 *
 * Returns: (transfer full): the blocked domains, sorted
 */
GStrv
lrs_lens_get_blocked(
	LrsLens  *self
){
	GPtrArray *out;
	GHashTableIter iter;
	gpointer key;

	g_return_val_if_fail(LRS_IS_LENS(self), NULL);
	out = g_ptr_array_new();
	g_hash_table_iter_init(&iter, self->blocked);
	while (g_hash_table_iter_next(&iter, &key, NULL))
		g_ptr_array_add(out, g_strdup(key));
	g_ptr_array_sort_values(out, (GCompareFunc)g_strcmp0);
	g_ptr_array_add(out, NULL);
	return (GStrv)g_ptr_array_free(out, FALSE);
}

/**
 * lrs_lens_is_empty:
 * @self: a #LrsLens
 *
 * Returns: %TRUE if the lens has no rules
 */
gboolean
lrs_lens_is_empty(
	LrsLens  *self
){
	g_return_val_if_fail(LRS_IS_LENS(self), TRUE);
	return g_hash_table_size(self->blocked) == 0 && g_hash_table_size(self->boosts) == 0 &&
	       g_hash_table_size(self->rewrites) == 0;
}
