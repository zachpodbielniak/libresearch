/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-lql-read.c - the `read "url"` LQL source command */

#define G_LOG_DOMAIN "libresearch"

#include "libresearch.h"
#include "lql/lrs-lql-read.h"

#include <string.h>

/*
 *   read "https://en.wikipedia.org/wiki/Tallow"
 *   read "https://a", "https://b", fresh: TRUE | fields title, page_content.summary
 *
 * One row per URL, in the order given, with the page_content record the
 * reader makes of it. Unlike search rows, any page is read: a page no site
 * adapter knows goes to the generic one (schema.org data and the page's
 * readable blocks). At most reader.max_pages URLs; they are read in
 * parallel and the run's time limit grows by one reader.timeout_ms.
 * A page that cannot be read gives a row with page_content NULL and a
 * warning; when none can be read the query fails with the first error.
 */

#define LRS_TYPE_LQL_READ_SOURCE (lrs_lql_read_source_get_type())
G_DECLARE_FINAL_TYPE(LrsLqlReadSource, lrs_lql_read_source, LRS, LQL_READ_SOURCE, GObject)

struct _LrsLqlReadSource
{
	GObject      parent_instance;

	LrsContext  *context;   /* borrowed: the context owns the environment */
};

static void lrs_lql_read_source_iface_init(LqlSourceInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LrsLqlReadSource, lrs_lql_read_source, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LQL_TYPE_SOURCE, lrs_lql_read_source_iface_init))

static void
lrs_lql_read_source_class_init(LrsLqlReadSourceClass *klass)
{
	(void)klass;
}

static void
lrs_lql_read_source_init(LrsLqlReadSource *self)
{
	(void)self;
}

static const struct
{
	const gchar   *name;
	LqlValueType   type;
	const gchar   *description;
} read_columns[] = {
	{ "url", LQL_VALUE_TYPE_STRING, "the page as given" },
	{ "title", LQL_VALUE_TYPE_STRING, "its title" },
	{ "host", LQL_VALUE_TYPE_STRING, "the URL's host, lower case" },
	{ "site", LQL_VALUE_TYPE_STRING, "the site's name (Wikipedia, Stack Overflow, ...)" },
	{ "kind", LQL_VALUE_TYPE_STRING, "article, qa, recipe, readme, issue, paper, manpage or thread" },
	{ "adapter", LQL_VALUE_TYPE_STRING, "the adapter that read it (mediawiki, stackexchange, ..., generic)" },
	{ "summary", LQL_VALUE_TYPE_STRING, "its first paragraph or description" },
	{ LRS_LQL_PAGE_CONTENT, LQL_VALUE_TYPE_RECORD, "the whole page record; NULL when it could not be read" },
};

static const gchar *
read_get_name(
	LqlSource  *source
){
	(void)source;
	return LRS_LQL_READ_COMMAND;
}

static GPtrArray *
read_get_columns(
	LqlSource  *source
){
	GPtrArray *columns = g_ptr_array_new_with_free_func((GDestroyNotify)lql_column_unref);
	guint i;

	(void)source;
	for (i = 0; i < G_N_ELEMENTS(read_columns); i++)
		g_ptr_array_add(columns, lql_column_new(read_columns[i].name, read_columns[i].type,
		                                        read_columns[i].description));
	return columns;
}

static GPtrArray *
read_get_parameters(
	LqlSource  *source
){
	GPtrArray *params = g_ptr_array_new_with_free_func((GDestroyNotify)lql_column_unref);

	(void)source;
	g_ptr_array_add(params, lql_column_new("fresh", LQL_VALUE_TYPE_BOOLEAN,
	                                       "TRUE reads the pages again instead of using cached copies"));
	return params;
}

static gint64
read_get_extra_time_ms(
	LqlSource        *source,
	LqlFetchRequest  *request
){
	(void)request;
	return lrs_config_get_int(lrs_context_get_config(LRS_LQL_READ_SOURCE(source)->context), "reader.timeout_ms");
}

/* ------------------------------------------------------------------------ */
/* Fetching                                                                 */
/* ------------------------------------------------------------------------ */

typedef struct
{
	LqlTable     *table;
	LqlExecutor  *executor;     /* nullable, borrowed */
	guint         pending;
	guint         read;
	GError       *first_error;
} ReadRun;

typedef struct
{
	GTask      *task;
	LqlRecord  *row;
} ReadRow;

static void
read_run_free(
	gpointer  data
){
	ReadRun *r = data;

	lql_table_unref(r->table);
	g_clear_error(&r->first_error);
	g_free(r);
}

static LqlValue *
member_value(
	JsonObject   *page,
	const gchar  *name
){
	const gchar *text = json_object_has_member(page, name) &&
		JSON_NODE_HOLDS_VALUE(json_object_get_member(page, name))
		? json_object_get_string_member(page, name) : NULL;

	return text != NULL ? lql_value_new_string(text) : lql_value_new_null();
}

static void
finish_run(
	GTask  *task
){
	ReadRun *r = g_task_get_task_data(task);

	if (r->read == 0 && r->first_error != NULL) {
		g_task_return_new_error(task, LQL_ERROR, LQL_ERROR_SOURCE, "read: %s", r->first_error->message);
		return;
	}
	g_task_return_pointer(task, lql_table_ref(r->table), (GDestroyNotify)lql_table_unref);
}

static void
on_read(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	ReadRow *slot = user_data;
	GTask *task = slot->task;
	ReadRun *r = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) page = lrs_reader_read_finish(LRS_CONTEXT(source), result, &error);

	if (page != NULL) {
		JsonObject *o = json_node_get_object(page);

		lql_record_take(slot->row, "title", member_value(o, "title"));
		lql_record_take(slot->row, "site", member_value(o, "site"));
		lql_record_take(slot->row, "kind", member_value(o, "kind"));
		lql_record_take(slot->row, "adapter", member_value(o, "adapter"));
		lql_record_take(slot->row, "summary", member_value(o, "summary"));
		lql_record_take(slot->row, LRS_LQL_PAGE_CONTENT, lrs_lql_value_from_json(page, LQL_VALUE_TYPE_ANY));
		r->read++;
	} else {
		LqlValue *url = lql_record_get(slot->row, "url");
		g_autofree gchar *warning = g_strdup_printf("read: %s: %s", lql_value_get_string(url), error->message);

		lrs_lql_executor_add_warning(r->executor, warning);
		if (r->first_error == NULL)
			r->first_error = g_steal_pointer(&error);
	}
	lql_record_unref(slot->row);
	g_free(slot);
	if (--r->pending == 0)
		finish_run(task);
	g_object_unref(task);
}

/* The URLs: String arguments, or Arrays of Strings. */
static gboolean
collect_urls(
	LqlFetchRequest  *request,
	GPtrArray        *urls,
	GError          **error
){
	guint i;
	guint j;

	for (i = 0; i < lql_fetch_request_get_n_args(request); i++) {
		LqlValue *arg = lql_fetch_request_get_arg(request, i);

		if (lql_value_get_value_type(arg) == LQL_VALUE_TYPE_STRING) {
			g_ptr_array_add(urls, (gpointer)lql_value_get_string(arg));
			continue;
		}
		if (lql_value_get_value_type(arg) == LQL_VALUE_TYPE_ARRAY) {
			GPtrArray *items = lql_value_get_array(arg);

			for (j = 0; j < items->len; j++) {
				LqlValue *item = g_ptr_array_index(items, j);

				if (lql_value_get_value_type(item) != LQL_VALUE_TYPE_STRING) {
					g_set_error_literal(error, LQL_ERROR, LQL_ERROR_ARGUMENT, "read: URLs must be Strings");
					return FALSE;
				}
				g_ptr_array_add(urls, (gpointer)lql_value_get_string(item));
			}
			continue;
		}
		g_set_error_literal(error, LQL_ERROR, LQL_ERROR_ARGUMENT,
		                    "read: takes URLs as Strings: read \"https://en.wikipedia.org/wiki/Tallow\"");
		return FALSE;
	}
	if (urls->len == 0) {
		g_set_error_literal(error, LQL_ERROR, LQL_ERROR_ARGUMENT,
		                    "read: takes at least one URL: read \"https://en.wikipedia.org/wiki/Tallow\"");
		return FALSE;
	}
	return TRUE;
}

static void
read_fetch_async(
	LqlSource            *source,
	LqlFetchRequest      *request,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	LrsLqlReadSource *self = LRS_LQL_READ_SOURCE(source);
	LrsConfig *config = lrs_context_get_config(self->context);
	g_autoptr(GTask) task = g_task_new(source, cancellable, callback, user_data);
	g_autoptr(GPtrArray) urls = g_ptr_array_new();
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) names = lql_fetch_request_list_params(request);
	LqlValue *fresh = lql_fetch_request_get_param(request, "fresh");
	LrsReaderFlags flags = LRS_READER_FLAG_ANY_PAGE;
	ReadRun *r;
	guint max = (guint)lrs_config_get_int(config, "reader.max_pages");
	guint i;

	g_task_set_source_tag(task, read_fetch_async);
	for (i = 0; names != NULL && names[i] != NULL; i++) {
		if (strcmp(names[i], "fresh") != 0) {
			g_task_return_new_error(task, LQL_ERROR, LQL_ERROR_ARGUMENT, "read: unknown parameter %s (known: fresh)",
			                        names[i]);
			return;
		}
	}
	if (fresh != NULL && !lql_value_is_null(fresh)) {
		if (lql_value_get_value_type(fresh) != LQL_VALUE_TYPE_BOOLEAN) {
			g_task_return_new_error(task, LQL_ERROR, LQL_ERROR_ARGUMENT, "read: fresh: must be TRUE or FALSE");
			return;
		}
		if (lql_value_get_boolean(fresh))
			flags |= LRS_READER_FLAG_NO_CACHE;
	}
	if (!collect_urls(request, urls, &error)) {
		g_task_return_error(task, g_steal_pointer(&error));
		return;
	}
	if (urls->len > max) {
		g_task_return_new_error(task, LQL_ERROR, LQL_ERROR_ARGUMENT,
		                        "read: at most %u URLs per query (reader.max_pages)", max);
		return;
	}
	if (lrs_lql_executor_is_confidential(lql_fetch_request_get_executor(request))) {
		g_task_return_new_error(task, LQL_ERROR, LQL_ERROR_SOURCE,
		                        "read: the query searched a confidential engine; it reads no pages");
		return;
	}

	/* one row per URL, filled as the pages arrive */
	r = g_new0(ReadRun, 1);
	r->table = lql_table_new();
	r->executor = lql_fetch_request_get_executor(request);
	for (i = 0; i < G_N_ELEMENTS(read_columns); i++)
		lql_table_add_column(r->table, read_columns[i].name, read_columns[i].type);
	g_task_set_task_data(task, r, read_run_free);
	r->pending = 1;
	for (i = 0; i < urls->len; i++) {
		const gchar *url = g_ptr_array_index(urls, i);
		g_autofree gchar *host = lrs_url_get_host(url);
		LqlRecord *row = lql_record_new();
		ReadRow *slot = g_new0(ReadRow, 1);
		guint c;

		for (c = 0; c < G_N_ELEMENTS(read_columns); c++)
			lql_record_take(row, read_columns[c].name, lql_value_new_null());
		lql_record_take(row, "url", lql_value_new_string(url));
		lql_record_take(row, "host", host != NULL ? lql_value_new_string(host) : lql_value_new_null());
		lql_table_take_row(r->table, lql_record_ref(row));
		slot->task = g_object_ref(task);
		slot->row = row;
		r->pending++;
		lrs_reader_read_async(self->context, url, flags, cancellable, on_read, slot);
	}
	if (--r->pending == 0)
		finish_run(task);
}

static LqlTable *
read_fetch_finish(
	LqlSource     *source,
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, source), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
lrs_lql_read_source_iface_init(LqlSourceInterface *iface)
{
	iface->get_name = read_get_name;
	iface->get_columns = read_get_columns;
	iface->get_parameters = read_get_parameters;
	iface->get_extra_time_ms = read_get_extra_time_ms;
	iface->fetch_async = read_fetch_async;
	iface->fetch_finish = read_fetch_finish;
}

/**
 * lrs_lql_read_source_new:
 * @context: the context pages are read in; it must outlive the source
 *
 * Returns: (transfer full): the `read` source command
 */
LqlSource *
lrs_lql_read_source_new(
	LrsContext  *context
){
	LrsLqlReadSource *self = g_object_new(LRS_TYPE_LQL_READ_SOURCE, NULL);

	self->context = context;
	return LQL_SOURCE(self);
}
