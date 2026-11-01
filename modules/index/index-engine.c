/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* index-engine.c - the personal index as a search engine */

#include "index-engine.h"

/*
 * Engine "index": a local engine (LrsEngineClass.search_local) that
 * answers from the personal index, so saved pages take part in every
 * web, news and code search and are ranked with the other engines'
 * results by rank fusion. engines.index.weight and .enabled apply as for
 * any engine; `-e index` searches it alone.
 */

struct _LrsIndexEngine
{
	LrsEngine        parent_instance;
	LrsIndexStore   *store;      /* NULL while the module is inactive */
	guint            per_page;
};

G_DEFINE_FINAL_TYPE(LrsIndexEngine, lrs_index_engine, LRS_TYPE_ENGINE)

static GPtrArray *
search_local(
	LrsEngine  *engine,
	LrsQuery   *query,
	GError    **error
){
	LrsIndexEngine *self = LRS_INDEX_ENGINE(engine);
	guint page = query->page > 0 ? query->page : 1;

	if (self->store == NULL)
		return g_ptr_array_new_with_free_func((GDestroyNotify)lrs_result_unref);
	return lrs_index_store_search(self->store, query->text, self->per_page, (page - 1) * self->per_page,
	                              error);
}

static void
lrs_index_engine_finalize(GObject *object)
{
	LrsIndexEngine *self = LRS_INDEX_ENGINE(object);

	g_clear_object(&self->store);
	G_OBJECT_CLASS(lrs_index_engine_parent_class)->finalize(object);
}

static void
lrs_index_engine_class_init(LrsIndexEngineClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = lrs_index_engine_finalize;
	LRS_ENGINE_CLASS(klass)->search_local = search_local;
}

static void
lrs_index_engine_init(LrsIndexEngine *self)
{
	self->per_page = 10;
}

/**
 * lrs_index_engine_new:
 * @store: the index searched
 * @per_page: results per page
 *
 * Returns: (transfer full): the engine "index"
 */
LrsEngine *
lrs_index_engine_new(
	LrsIndexStore  *store,
	guint           per_page
){
	LrsIndexEngine *self = g_object_new(LRS_INDEX_TYPE_ENGINE,
		"id", "index",
		"name", "Personal index",
		"description", "Pages you read or saved through libresearch",
		"categories", (guint)((1u << LRS_CATEGORY_WEB) | (1u << LRS_CATEGORY_NEWS) | (1u << LRS_CATEGORY_CODE)),
		"paging", TRUE,
		NULL);

	self->store = store != NULL ? g_object_ref(store) : NULL;
	self->per_page = per_page > 0 ? per_page : 10;
	return LRS_ENGINE(self);
}

/**
 * lrs_index_engine_set_store:
 * @self: a #LrsIndexEngine
 * @store: (nullable): the index, %NULL when the module is deactivated
 */
void
lrs_index_engine_set_store(
	LrsIndexEngine  *self,
	LrsIndexStore   *store
){
	g_return_if_fail(LRS_INDEX_IS_ENGINE(self));
	g_set_object(&self->store, store);
}
