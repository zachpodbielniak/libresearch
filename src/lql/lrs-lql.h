/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-lql.h - LQL in libresearch: the search source, predicates, running queries */

#ifndef LRS_LQL_H
#define LRS_LQL_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <gio/gio.h>
#include <json-glib/json-glib.h>
#include <lql.h>
#include "lrs-types.h"

G_BEGIN_DECLS

/**
 * LRS_LQL_SEARCH_COMMAND:
 *
 * The source command that runs a search: `search "text", category: CODE`.
 */
#define LRS_LQL_SEARCH_COMMAND "search"

/**
 * LRS_LQL_READ_COMMAND:
 *
 * The LQL source command that reads pages by URL: read "https://...".
 */
#define LRS_LQL_READ_COMMAND "read"

/**
 * LRS_LQL_PAGE_CONTENT:
 *
 * The column a search row's page record goes in, filled only when the
 * query names it.
 */
#define LRS_LQL_PAGE_CONTENT "page_content"

/**
 * LRS_LQL_PREFIX:
 *
 * A search box prefix that marks the rest of the text as LQL.
 */
#define LRS_LQL_PREFIX "lql:"

/**
 * LRS_QUERY_SCHEMA:
 *
 * The schema name of the query document (/api/v1/query, `query --json`).
 */
#define LRS_QUERY_SCHEMA "libresearch.query/1"

/**
 * LrsLqlResult:
 * @table: the rows the query produced
 * @responses: (element-type LrsSearchResponse): every search the query ran,
 *   in the order they finished (engine statuses, suggestions, infoboxes)
 * @explain: (nullable): the plan, when it was asked for
 * @confidential: whether any search touched a confidential engine
 * @elapsed_ms: wall time of the whole query
 * @warnings: (element-type utf8): parts of the run that did not work but
 *   did not stop it, such as a page_content page that could not be read
 *
 * What running an LQL query returns.
 */
typedef struct _LrsLqlResult LrsLqlResult;

struct _LrsLqlResult
{
	LqlTable     *table;
	GPtrArray    *responses;
	gchar        *explain;
	gboolean      confidential;
	gint64        elapsed_ms;
	GPtrArray    *warnings;

	/*< private >*/
	gint          ref_count;
};

GType lrs_lql_result_get_type(void) G_GNUC_CONST;
#define LRS_TYPE_LQL_RESULT (lrs_lql_result_get_type())

LrsLqlResult *
lrs_lql_result_new(void);

LrsLqlResult *
lrs_lql_result_ref(
	LrsLqlResult  *self
);

void
lrs_lql_result_unref(
	LrsLqlResult  *self
);

GPtrArray *
lrs_lql_result_collect_statuses(
	const LrsLqlResult  *self
);

GPtrArray *
lrs_lql_search_columns(void);

LqlTable *
lrs_lql_search_table_new(void);

void
lrs_lql_read_pages_async(
	LrsContext           *context,
	LqlFetchRequest      *request,
	LqlTable             *table,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
);

LqlTable *
lrs_lql_read_pages_finish(
	GAsyncResult  *result,
	GError       **error
);

gint64
lrs_lql_read_pages_extra_time_ms(
	LrsContext       *context,
	LqlFetchRequest  *request
);

void
lrs_lql_executor_add_warning(
	LqlExecutor  *executor,
	const gchar  *warning
);

LqlValue *
lrs_lql_value_from_json(
	JsonNode      *node,
	LqlValueType   type
);

LqlRecord *
lrs_lql_search_row(
	LrsResult  *result
);

LqlEnvironment *
lrs_lql_environment_new(
	LrsContext  *context
);

gboolean
lrs_lql_split(
	LqlEnvironment  *environment,
	const gchar     *text,
	gboolean         expected,
	gchar          **out_query,
	guint           *out_text_start,
	guint           *out_query_start
);

gboolean
lrs_lql_detect(
	LqlEnvironment  *environment,
	const gchar     *text,
	gchar          **out_query
);

gchar *
lrs_lql_normalize(
	LqlEnvironment  *environment,
	const gchar     *text
);

gchar *
lrs_lql_quote(
	const gchar  *text
);

void
lrs_lql_run_async(
	LrsContext           *context,
	const gchar          *text,
	LrsQuery             *base,
	LrsLens              *lens,
	gboolean              explain,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
);

LrsLqlResult *
lrs_lql_run_finish(
	LrsContext    *context,
	GAsyncResult  *result,
	GError       **error
);

LrsLqlResult *
lrs_lql_run_sync(
	LrsContext    *context,
	const gchar   *text,
	LrsQuery      *base,
	LrsLens       *lens,
	gboolean       explain,
	GCancellable  *cancellable,
	GError       **error
);

gchar *
lrs_lql_explain(
	LrsContext   *context,
	const gchar  *text,
	LrsQuery     *base,
	GError      **error
);

gboolean
lrs_lql_executor_is_confidential(
	LqlExecutor  *executor
);

LrsQuery *
lrs_lql_executor_get_base(
	LqlExecutor  *executor
);

LrsLens *
lrs_lql_executor_get_lens(
	LqlExecutor  *executor
);

gboolean
lrs_lql_check_model_call(
	LqlBatchCall  *call,
	const gchar   *service,
	GError       **error
);

gchar *
lrs_lql_describe_row(
	LqlRecord  *row,
	guint       max_chars
);

const gchar *
lrs_lql_executor_get_search_text(
	LqlExecutor  *executor
);

JsonNode *
lrs_lql_value_to_json(
	const LqlValue  *value
);

JsonNode *
lrs_lql_result_to_json(
	const LrsLqlResult   *self,
	const gchar          *text,
	const gchar * const  *fields,
	GError              **error
);

LrsLqlResult *
lrs_lql_result_from_json(
	JsonNode  *node,
	GError   **error
);

gchar *
lrs_serialize_table(
	const LrsLqlResult   *self,
	const gchar          *text,
	LrsOutputFormat       format,
	const gchar * const  *fields,
	GError              **error
);

gchar *
lrs_lql_row_guid(
	LqlTable   *table,
	LqlRecord  *row
);

gchar *
lrs_lql_result_to_rss(
	const LrsLqlResult  *self,
	const gchar         *title,
	const gchar         *link,
	const gchar         *description,
	GHashTable          *first_seen
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LrsLqlResult, lrs_lql_result_unref)

G_END_DECLS

#endif /* LRS_LQL_H */
