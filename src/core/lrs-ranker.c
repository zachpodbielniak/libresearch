/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-ranker.c - merging and ranking results from several engines */

#include "core/lrs-ranker.h"
#include "core/lrs-url.h"
#include "model/lrs-model.h"

#include <stdlib.h>
#include <string.h>

/*
 * Weighted reciprocal-rank fusion. Each engine contributes
 *
 *     weight(engine) / (k + rank)
 *
 * for every result it returned, where rank is the result's 1-based
 * position in that engine's list. A page several engines agree on
 * accumulates score from each, so consensus rises to the top without any
 * engine's raw scores (which are not comparable) being involved. k damps
 * the advantage of the very first positions; 60 is the customary value.
 */

/* Merges the facts a later engine knows that the first one did not. */
static void
merge_into(
	LrsResult  *dst,
	LrsResult  *src
){
	GHashTableIter iter;
	gpointer key;
	gpointer value;
	guint i;

	for (i = 0; i < src->engines->len; i++)
		lrs_result_add_engine(dst, g_ptr_array_index(src->engines, i));
	if ((dst->snippet == NULL || strlen(dst->snippet) < 40) && src->snippet != NULL &&
	    (dst->snippet == NULL || strlen(src->snippet) > strlen(dst->snippet)))
		lrs_result_set_string(&dst->snippet, src->snippet);
	if (dst->thumbnail == NULL)
		lrs_result_set_string(&dst->thumbnail, src->thumbnail);
	if (dst->image == NULL)
		lrs_result_set_string(&dst->image, src->image);
	if (dst->published == NULL)
		lrs_result_set_string(&dst->published, src->published);
	if (dst->author == NULL)
		lrs_result_set_string(&dst->author, src->author);
	g_hash_table_iter_init(&iter, src->extra);
	while (g_hash_table_iter_next(&iter, &key, &value)) {
		if (!g_hash_table_contains(dst->extra, key))
			lrs_result_set_extra(dst, key, value);
	}
}

/**
 * lrs_ranker_merge:
 * @engine_results: (element-type GPtrArray): one result list per engine,
 *   in engine order; each list in that engine's rank order
 * @weights: (nullable) (element-type utf8 gdouble): engine id -> weight
 *   (pointer to gdouble); missing engines weigh 1.0
 * @k: the fusion constant
 *
 * Deduplicates by normalized URL (the first occurrence keeps its title and
 * URL; later ones add their engine and fill missing fields), scores with
 * weighted RRF and sorts with lrs_ranker_sort(). Input results are not
 * modified; merged results are copies.
 *
 * Returns: (transfer full) (element-type LrsResult): the merged list
 */
GPtrArray *
lrs_ranker_merge(
	GPtrArray   *engine_results,
	GHashTable  *weights,
	guint        k
){
	g_autoptr(GHashTable) by_key = NULL;
	GPtrArray *merged;
	guint e;
	guint i;

	merged = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_result_unref);
	by_key = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	if (k == 0)
		k = 60;

	for (e = 0; engine_results != NULL && e < engine_results->len; e++) {
		GPtrArray *list = g_ptr_array_index(engine_results, e);

		for (i = 0; list != NULL && i < list->len; i++) {
			LrsResult *result = g_ptr_array_index(list, i);
			g_autofree gchar *key = NULL;
			LrsResult *existing;
			gdouble weight;
			gdouble *w;
			guint rank;
			guint j;

			key = result->normalized_url != NULL ? g_strdup(result->normalized_url)
			                                     : lrs_url_normalize(result->url);
			rank = result->position > 0 ? result->position : i + 1;

			/* every engine that returned it contributes its own rank */
			weight = 0.0;
			for (j = 0; j < result->engines->len; j++) {
				w = weights != NULL ? g_hash_table_lookup(weights, g_ptr_array_index(result->engines, j))
				                    : NULL;
				weight += w != NULL ? *w : 1.0;
			}
			if (result->engines->len == 0)
				weight = 1.0;

			existing = g_hash_table_lookup(by_key, key);
			if (existing != NULL) {
				merge_into(existing, result);
				existing->score += weight / (gdouble)(k + rank);
				continue;
			}
			existing = lrs_result_copy(result);
			lrs_result_set_string(&existing->normalized_url, key);
			existing->score = weight / (gdouble)(k + rank);
			g_hash_table_insert(by_key, g_steal_pointer(&key), existing);
			g_ptr_array_add(merged, existing);
		}
	}
	lrs_ranker_sort(merged);
	return merged;
}

typedef struct
{
	LrsResult  *result;
	guint       order;
} SortItem;

static gint
compare_items(
	const void  *a,
	const void  *b
){
	const SortItem *ia = a;
	const SortItem *ib = b;

	if (ia->result->score > ib->result->score)
		return -1;
	if (ia->result->score < ib->result->score)
		return 1;
	if (ia->result->engines->len != ib->result->engines->len)
		return ia->result->engines->len > ib->result->engines->len ? -1 : 1;
	return (ia->order > ib->order) - (ia->order < ib->order);
}

/**
 * lrs_ranker_sort:
 * @results: (element-type LrsResult): results to sort in place
 *
 * Orders by score (descending), then by number of agreeing engines, then
 * by current order, so equal results keep a deterministic order.
 */
void
lrs_ranker_sort(
	GPtrArray  *results
){
	SortItem *items;
	guint i;

	if (results == NULL || results->len < 2)
		return;
	items = g_new(SortItem, results->len);
	for (i = 0; i < results->len; i++) {
		items[i].result = g_ptr_array_index(results, i);
		items[i].order = i;
	}
	qsort(items, results->len, sizeof(SortItem), compare_items);
	for (i = 0; i < results->len; i++)
		results->pdata[i] = items[i].result;
	g_free(items);
}
