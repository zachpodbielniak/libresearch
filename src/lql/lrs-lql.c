/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-lql.c - LQL in libresearch: the search source, predicates, running queries */

#define G_LOG_DOMAIN "libresearch"

#include "libresearch.h"
#include <errno.h>
#include <math.h>
#include <string.h>

/*
 * How a query flows:
 *
 *   text --lrs_lql_detect--> LQL --lql_environment_prepare--> LqlQuery
 *        (pipe shorthand, "lql:")     (parse, check, plan: the planner asks
 *                                      the search source to classify each
 *                                      filter conjunct right after it)
 *
 *   The search source turns every conjunct it can express into an
 *   LrsConstraint (site, filetype, intitle, inurl, intext, phrase, host,
 *   published ranges, result extras) and answers EXACT: each engine renders
 *   the constraints it supports into its own operators, and the search
 *   service checks the rest on the results (see lrs-search-service.c,
 *   apply_constraints). Everything else stays a local LQL filter.
 *
 * Per-run state (the base query, lens and the responses of every search the
 * query ran) lives on the LqlExecutor as object data, so sub-pipelines and
 * module functions see it too: model-backed functions refuse to send rows
 * on when any search of the run was confidential.
 */

#define RUN_DATA_KEY "lrs-lql-run"

/* the run being explained on this thread (explaining executes nothing) */
static GPrivate explaining = G_PRIVATE_INIT(NULL);

/* ------------------------------------------------------------------------ */
/* LrsLqlResult                                                             */
/* ------------------------------------------------------------------------ */

G_DEFINE_BOXED_TYPE(LrsLqlResult, lrs_lql_result, lrs_lql_result_ref, lrs_lql_result_unref)

/**
 * lrs_lql_result_new:
 *
 * An empty result: no table, no responses.
 *
 * Returns: (transfer full): the result
 */
LrsLqlResult *
lrs_lql_result_new(void)
{
	LrsLqlResult *self = g_new0(LrsLqlResult, 1);

	self->ref_count = 1;
	self->responses = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_search_response_unref);
	self->warnings = g_ptr_array_new_with_free_func(g_free);
	return self;
}

/**
 * lrs_lql_result_ref:
 * @self: a result
 *
 * Returns: (transfer full): @self with an extra reference
 */
LrsLqlResult *
lrs_lql_result_ref(
	LrsLqlResult  *self
){
	g_return_val_if_fail(self != NULL, NULL);
	g_atomic_int_inc(&self->ref_count);
	return self;
}

/**
 * lrs_lql_result_unref:
 * @self: (transfer full): a result
 *
 * Drops a reference; the last one frees the table and responses.
 */
void
lrs_lql_result_unref(
	LrsLqlResult  *self
){
	if (self == NULL || !g_atomic_int_dec_and_test(&self->ref_count))
		return;
	g_clear_pointer(&self->table, lql_table_unref);
	g_ptr_array_unref(self->responses);
	g_clear_pointer(&self->warnings, g_ptr_array_unref);
	g_free(self->explain);
	g_free(self);
}

/**
 * lrs_lql_result_collect_statuses:
 * @self: a result
 *
 * Collects the engine statuses of every search the query ran.
 *
 * Returns: (transfer container) (element-type LrsEngineStatus): the statuses
 */
GPtrArray *
lrs_lql_result_collect_statuses(
	const LrsLqlResult  *self
){
	GPtrArray *statuses = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_engine_status_unref);
	guint i;
	guint j;

	g_return_val_if_fail(self != NULL, statuses);
	for (i = 0; i < self->responses->len; i++) {
		LrsSearchResponse *response = g_ptr_array_index(self->responses, i);

		for (j = 0; j < response->statuses->len; j++)
			g_ptr_array_add(statuses, lrs_engine_status_ref(g_ptr_array_index(response->statuses, j)));
	}
	return statuses;
}

/* ------------------------------------------------------------------------ */
/* Per-run state                                                            */
/* ------------------------------------------------------------------------ */

typedef struct
{
	LrsQuery   *base;          /* nullable: defaults for every search */
	LrsLens    *lens;          /* nullable: the context's lens */
	GPtrArray  *responses;     /* LrsSearchResponse */
	GPtrArray  *warnings;      /* gchar*: lrs_lql_executor_add_warning() */
	gboolean    confidential;
} RunState;

static void
run_state_free(
	gpointer  data
){
	RunState *run = data;

	g_clear_pointer(&run->base, lrs_query_unref);
	g_clear_object(&run->lens);
	g_ptr_array_unref(run->responses);
	g_ptr_array_unref(run->warnings);
	g_free(run);
}

/* The state of the run @executor belongs to, created on first use (a host
 * may run the environment's queries without lrs_lql_run_async). */
static RunState *
run_state_get(
	LqlExecutor  *executor
){
	RunState *run;

	if (executor == NULL)
		return NULL;
	run = g_object_get_data(G_OBJECT(executor), RUN_DATA_KEY);
	if (run == NULL) {
		run = g_new0(RunState, 1);
		run->responses = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_search_response_unref);
		run->warnings = g_ptr_array_new_with_free_func(g_free);
		g_object_set_data_full(G_OBJECT(executor), RUN_DATA_KEY, run, run_state_free);
	}
	return run;
}

/**
 * lrs_lql_executor_is_confidential:
 * @executor: the executor running a query
 *
 * Whether any search the query ran so far touched a confidential engine (a
 * token's repositories, business records). Functions that send rows to a
 * model or another service refuse when this is %TRUE.
 *
 * Returns: %TRUE if the run's rows are confidential
 */
gboolean
lrs_lql_executor_is_confidential(
	LqlExecutor  *executor
){
	RunState *run;

	g_return_val_if_fail(executor == NULL || LQL_IS_EXECUTOR(executor), FALSE);
	run = executor != NULL ? g_object_get_data(G_OBJECT(executor), RUN_DATA_KEY) : NULL;
	return run != NULL && run->confidential;
}

/**
 * lrs_lql_executor_add_warning:
 * @executor: (nullable): the executor running a query
 * @warning: what failed without stopping the run
 *
 * Adds a line to the run's warnings (#LrsLqlResult's @warnings): shown
 * under the /query table, as "! warning:" lines by the CLI and in the
 * JSON document's "warnings".
 */
void
lrs_lql_executor_add_warning(
	LqlExecutor  *executor,
	const gchar  *warning
){
	RunState *run = run_state_get(executor);

	g_return_if_fail(warning != NULL);
	if (run == NULL)
		return;
	if (run->warnings->len < 50)
		g_ptr_array_add(run->warnings, g_strdup(warning));
}

/**
 * lrs_lql_executor_get_search_text:
 * @executor: the executor running a query
 *
 * Returns: (nullable): the text of the first search the query ran, for
 *   functions that judge rows against it (decide_relevance)
 */
const gchar *
lrs_lql_executor_get_search_text(
	LqlExecutor  *executor
){
	RunState *run;

	g_return_val_if_fail(executor == NULL || LQL_IS_EXECUTOR(executor), NULL);
	run = executor != NULL ? g_object_get_data(G_OBJECT(executor), RUN_DATA_KEY) : NULL;
	if (run == NULL || run->responses->len == 0)
		return NULL;
	return ((LrsSearchResponse *)g_ptr_array_index(run->responses, 0))->query->text;
}

/**
 * lrs_lql_executor_get_base:
 * @executor: (nullable): the executor running a query
 *
 * The defaults every search of the run starts from (the request's search
 * parameters and the visitor's preferences), for module sources that
 * search too (research).
 *
 * Returns: (transfer none) (nullable): the base query, %NULL for none
 */
LrsQuery *
lrs_lql_executor_get_base(
	LqlExecutor  *executor
){
	RunState *run;

	g_return_val_if_fail(executor == NULL || LQL_IS_EXECUTOR(executor), NULL);
	run = executor != NULL ? g_object_get_data(G_OBJECT(executor), RUN_DATA_KEY) : NULL;
	return run != NULL ? run->base : NULL;
}

/**
 * lrs_lql_executor_get_lens:
 * @executor: (nullable): the executor running a query
 *
 * Returns: (transfer none) (nullable): the lens the run's searches use,
 *   %NULL for none
 */
LrsLens *
lrs_lql_executor_get_lens(
	LqlExecutor  *executor
){
	RunState *run;

	g_return_val_if_fail(executor == NULL || LQL_IS_EXECUTOR(executor), NULL);
	run = executor != NULL ? g_object_get_data(G_OBJECT(executor), RUN_DATA_KEY) : NULL;
	return run != NULL ? run->lens : NULL;
}

/**
 * lrs_lql_check_model_call:
 * @call: a batch function call about to send rows to @service
 * @service: what the rows would go to ("the AI provider")
 * @error: return location for a #GError
 *
 * The guard every model-backed LQL function runs first: rows of a run that
 * touched a confidential engine are never sent anywhere.
 * (The row cap, lql.max_model_rows, is the function's max_rows, which the
 * executor enforces before the call.)
 *
 * Returns: %TRUE if the rows may be sent
 */
gboolean
lrs_lql_check_model_call(
	LqlBatchCall  *call,
	const gchar   *service,
	GError       **error
){
	if (lrs_lql_executor_is_confidential(lql_batch_call_get_executor(call))) {
		g_set_error(error, LQL_ERROR, LQL_ERROR_EVALUATION,
		            "the query searched a confidential engine; its rows are not sent to %s", service);
		return FALSE;
	}
	return TRUE;
}

/**
 * lrs_lql_describe_row:
 * @row: a row
 * @max_chars: most characters of each field's text; 0 for no limit
 *
 * The text a model is shown for one row: title, URL and snippet for a
 * search row, otherwise every non-empty field as "name: value".
 *
 * Returns: (transfer full): the description, one field per line
 */
gchar *
lrs_lql_describe_row(
	LqlRecord  *row,
	guint       max_chars
){
	static const gchar * const result_fields[] = { "title", "url", "snippet", NULL };
	GString *out = g_string_new(NULL);
	gboolean is_result = lql_record_has(row, "url") && lql_record_has(row, "title");
	guint i;

	for (i = 0; i < lql_record_get_n_fields(row); i++) {
		const gchar *name = lql_record_get_field_name(row, i);
		LqlValue *value = lql_record_get_field_value(row, i);
		g_autofree gchar *text = NULL;

		if (lql_value_is_null(value) || (is_result && !g_strv_contains(result_fields, name)))
			continue;
		text = lql_value_to_string(value);
		if (text[0] == '\0')
			continue;
		if (max_chars > 0 && g_utf8_strlen(text, -1) > (glong)max_chars) {
			gchar *cut = g_utf8_substring(text, 0, max_chars);

			g_free(text);
			text = g_strconcat(cut, "\xe2\x80\xa6", NULL);
			g_free(cut);
		}
		g_string_append_printf(out, "%s%s: %s", out->len > 0 ? "\n" : "", name, text);
	}
	return g_string_free(out, FALSE);
}

/* ------------------------------------------------------------------------ */
/* Predicates to constraints                                                */
/* ------------------------------------------------------------------------ */

/* The search predicate functions, their constraint kind and help. */
typedef struct
{
	const gchar        *name;
	LrsConstraintKind   kind;
	const gchar        *description;
} PredicateInfo;

static const PredicateInfo predicates[] = {
	{ "site", LRS_CONSTRAINT_SITE, "the result's host is the domain or under it (site:)" },
	{ "filetype", LRS_CONSTRAINT_FILETYPE, "the URL's path ends in the extension (filetype:)" },
	{ "intitle", LRS_CONSTRAINT_INTITLE, "the title contains the text, ignoring case (intitle:)" },
	{ "inurl", LRS_CONSTRAINT_INURL, "the URL contains the text, ignoring case (inurl:)" },
	{ "intext", LRS_CONSTRAINT_INTEXT, "the title or snippet contains the text, ignoring case (intext:)" },
	{ "phrase", LRS_CONSTRAINT_PHRASE, "the exact phrase appears in the title or snippet (\"...\")" },
};

static const PredicateInfo *
predicate_lookup(
	const gchar  *name
){
	guint i;

	for (i = 0; name != NULL && i < G_N_ELEMENTS(predicates); i++) {
		if (strcmp(predicates[i].name, name) == 0)
			return &predicates[i];
	}
	return NULL;
}

/* Evaluates a row-independent expression; NULL when it reads a field or
 * fails, which keeps the conjunct local. */
static LqlValue *
evaluate_constant(
	LqlFetchRequest  *request,
	LqlNode          *node
){
	g_autoptr(GError) error = NULL;

	return lql_fetch_request_evaluate(request, node, &error);
}

/* The text of a constant scalar: strings as they are, numbers and booleans
 * printed; NULL for anything else. */
static gchar *
evaluate_text(
	LqlFetchRequest  *request,
	LqlNode          *node
){
	g_autoptr(LqlValue) value = evaluate_constant(request, node);

	if (value == NULL)
		return NULL;
	switch (lql_value_get_value_type(value)) {
	case LQL_VALUE_TYPE_STRING:
		return g_strdup(lql_value_get_string(value));
	case LQL_VALUE_TYPE_INT:
	case LQL_VALUE_TYPE_DOUBLE:
	case LQL_VALUE_TYPE_BOOLEAN:
		return lql_value_to_string(value);
	default:
		return NULL;
	}
}

static LqlOperator
mirror_operator(
	LqlOperator  op
){
	switch (op) {
	case LQL_OP_LT: return LQL_OP_GT;
	case LQL_OP_LE: return LQL_OP_GE;
	case LQL_OP_GT: return LQL_OP_LT;
	case LQL_OP_GE: return LQL_OP_LE;
	default:        return op;
	}
}

/* Splits a comparison into (field, operator, other side) with the field on
 * the left; FALSE when neither side is a plain field. */
static gboolean
split_comparison(
	LqlNode       *node,
	LqlNode      **out_field,
	LqlOperator   *out_op,
	LqlNode      **out_other
){
	LqlNode *left;
	LqlNode *right;

	if (lql_node_get_kind(node) != LQL_NODE_BINARY || lql_node_get_n_children(node) != 2)
		return FALSE;
	left = lql_node_get_child(node, 0);
	right = lql_node_get_child(node, 1);
	if (lql_node_get_kind(left) == LQL_NODE_FIELD) {
		*out_field = left;
		*out_op = lql_node_get_operator(node);
		*out_other = right;
		return TRUE;
	}
	if (lql_node_get_kind(right) == LQL_NODE_FIELD) {
		*out_field = right;
		*out_op = mirror_operator(lql_node_get_operator(node));
		*out_other = left;
		return TRUE;
	}
	return FALSE;
}

static gboolean
is_time_kind(
	LrsConstraintKind  kind
){
	return kind == LRS_CONSTRAINT_AFTER || kind == LRS_CONSTRAINT_BEFORE;
}

/* One leaf predicate to one constraint, or NULL when it does not map:
 *   site("x") filetype intitle inurl intext phrase   the predicate functions
 *   not <leaf>                                       negated
 *   host == "x" / host != "x"                        HOST
 *   published >= / > / < / <= <timestamp>            AFTER / BEFORE
 *   extra.NAME == / > / >= / < / <= / != <scalar>    QUALIFIER
 */
static LrsConstraint *
map_leaf(
	LqlFetchRequest  *request,
	LqlNode          *node,
	gboolean          negated
){
	LqlNodeKind kind = lql_node_get_kind(node);
	LqlNode *field;
	LqlNode *other;
	LqlOperator op;

	/* not <leaf> */
	if (kind == LQL_NODE_UNARY && lql_node_get_operator(node) == LQL_OP_NOT)
		return map_leaf(request, lql_node_get_child(node, 0), !negated);

	/* the predicate functions */
	if (kind == LQL_NODE_CALL) {
		const PredicateInfo *info = predicate_lookup(lql_node_get_name(node));
		g_autofree gchar *text = NULL;
		LrsConstraint *c;

		if (info == NULL || lql_node_get_n_children(node) != 1)
			return NULL;
		text = evaluate_text(request, lql_node_get_child(node, 0));
		if (text == NULL || *g_strstrip(text) == '\0')
			return NULL;
		c = lrs_constraint_new(info->kind, text);
		lrs_constraint_set_negated(c, negated);
		return c;
	}

	if (!split_comparison(node, &field, &op, &other))
		return NULL;

	/* host == "x" */
	if (lql_node_is_field(field, "host") && (op == LQL_OP_EQ || op == LQL_OP_NE)) {
		g_autofree gchar *text = evaluate_text(request, other);
		LrsConstraint *c;

		if (text == NULL || *text == '\0')
			return NULL;
		c = lrs_constraint_new(LRS_CONSTRAINT_HOST, text);
		lrs_constraint_set_negated(c, (op == LQL_OP_NE) != negated);
		return c;
	}

	/* published ranges; a negated range would keep unknown dates, which
	 * NULL comparisons never do, so those stay local */
	if (lql_node_is_field(field, "published") && !negated &&
	    (op == LQL_OP_GE || op == LQL_OP_GT || op == LQL_OP_LT || op == LQL_OP_LE)) {
		g_autoptr(LqlValue) value = evaluate_constant(request, other);
		gint64 usec;

		if (value == NULL || lql_value_get_value_type(value) != LQL_VALUE_TYPE_TIMESTAMP)
			return NULL;
		usec = lql_value_get_timestamp(value);
		/* AFTER is "at or after", BEFORE is "strictly before" */
		if (op == LQL_OP_GT || op == LQL_OP_LE)
			usec += 1;
		return lrs_constraint_new_time(op == LQL_OP_GE || op == LQL_OP_GT ? LRS_CONSTRAINT_AFTER : LRS_CONSTRAINT_BEFORE,
		                               usec);
	}

	/* extra.NAME OP value: an engine qualifier ("stars:>100") */
	{
		const gchar * const *path = lql_node_get_path(field);
		const gchar *qop = NULL;
		g_autofree gchar *text = NULL;
		LrsConstraint *c;

		if (path == NULL || g_strv_length((gchar **)path) != 2 || strcmp(path[0], "extra") != 0)
			return NULL;
		switch (op) {
		case LQL_OP_EQ: qop = "=";  break;
		case LQL_OP_NE: qop = "=";  negated = !negated; break;
		case LQL_OP_GT: qop = ">";  break;
		case LQL_OP_GE: qop = ">="; break;
		case LQL_OP_LT: qop = "<";  break;
		case LQL_OP_LE: qop = "<="; break;
		default:        return NULL;
		}
		text = evaluate_text(request, other);
		if (text == NULL || *text == '\0')
			return NULL;
		c = lrs_constraint_new_qualifier(path[1], qop, text);
		lrs_constraint_set_negated(c, negated);
		return c;
	}
}

static void
collect_disjuncts(
	LqlNode    *node,
	GPtrArray  *out
){
	if (lql_node_get_kind(node) == LQL_NODE_BINARY && lql_node_get_operator(node) == LQL_OP_OR) {
		collect_disjuncts(lql_node_get_child(node, 0), out);
		collect_disjuncts(lql_node_get_child(node, 1), out);
		return;
	}
	g_ptr_array_add(out, node);
}

/* One filter conjunct to constraints, appended to @out; FALSE (and @out
 * untouched) when any part of it does not map. An "or" of leaves, or
 * "host in [...]", becomes an OR group numbered @group. */
static gboolean
map_conjunct(
	LqlFetchRequest  *request,
	LqlNode          *node,
	guint             group,
	GPtrArray        *out
){
	g_autoptr(GPtrArray) disjuncts = g_ptr_array_new();
	g_autoptr(GPtrArray) mapped = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_constraint_unref);
	guint i;

	/* host in ["a", "b"] */
	if (lql_node_get_kind(node) == LQL_NODE_IN && !lql_node_get_negated(node) &&
	    lql_node_is_field(lql_node_get_child(node, 0), "host")) {
		g_autoptr(LqlValue) list = evaluate_constant(request, lql_node_get_child(node, 1));
		GPtrArray *items;

		if (list == NULL || lql_value_get_value_type(list) != LQL_VALUE_TYPE_ARRAY)
			return FALSE;
		items = lql_value_get_array(list);
		if (items->len == 0)
			return FALSE;
		for (i = 0; i < items->len; i++) {
			LqlValue *item = g_ptr_array_index(items, i);
			LrsConstraint *c;

			if (lql_value_get_value_type(item) != LQL_VALUE_TYPE_STRING || *lql_value_get_string(item) == '\0')
				return FALSE;
			c = lrs_constraint_new(LRS_CONSTRAINT_HOST, lql_value_get_string(item));
			if (items->len > 1)
				lrs_constraint_set_group(c, group);
			g_ptr_array_add(mapped, c);
		}
		for (i = 0; i < mapped->len; i++)
			g_ptr_array_add(out, lrs_constraint_ref(g_ptr_array_index(mapped, i)));
		return TRUE;
	}

	collect_disjuncts(node, disjuncts);
	for (i = 0; i < disjuncts->len; i++) {
		LrsConstraint *c = map_leaf(request, g_ptr_array_index(disjuncts, i), FALSE);

		if (c == NULL)
			return FALSE;
		g_ptr_array_add(mapped, c);
		/* alternatives are positive, non-date leaves: engines can join
		 * those with their "or" operator */
		if (disjuncts->len > 1) {
			if (lrs_constraint_get_negated(c) || is_time_kind(lrs_constraint_get_kind(c)))
				return FALSE;
			lrs_constraint_set_group(c, group);
		}
	}
	for (i = 0; i < mapped->len; i++)
		g_ptr_array_add(out, lrs_constraint_ref(g_ptr_array_index(mapped, i)));
	return TRUE;
}

/* The constraints of every conjunct already classified EXACT. */
static GPtrArray *
request_constraints(
	LqlFetchRequest  *request
){
	GPtrArray *out = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_constraint_unref);
	guint n = lql_fetch_request_get_n_predicates(request);
	guint i;

	for (i = 0; i < n; i++) {
		if (lql_fetch_request_get_pushdown(request, i) == LQL_PUSHDOWN_EXACT)
			(void)map_conjunct(request, lql_fetch_request_get_predicate(request, i), i + 1, out);
	}
	return out;
}

/* ------------------------------------------------------------------------ */
/* page_content: reading result pages on demand                             */
/* ------------------------------------------------------------------------ */

/*
 * A source whose rows carry a "url" (search, personal_index) calls
 * lrs_lql_read_pages_async() with its table before returning it. Nothing
 * happens unless the query names page_content (LQL's column demand), the
 * reader may run here and the run is not confidential; then the first
 * reader.max_pages rows a site adapter knows are read in parallel and
 * their page_content filled. A page that cannot be read stays NULL and
 * becomes one of the run's warnings.
 */

typedef struct
{
	LqlTable      *table;
	LqlExecutor   *executor;   /* nullable, borrowed: outlives the fetch */
	guint          pending;
} ReadPages;

typedef struct
{
	GTask      *task;
	LqlRecord  *row;
	gchar      *url;
} ReadSlot;

static void
read_pages_free(
	gpointer  data
){
	ReadPages *r = data;

	lql_table_unref(r->table);
	g_free(r);
}

static gboolean
pages_wanted(
	LrsContext       *context,
	LqlFetchRequest  *request
){
	LrsConfig *config = lrs_context_get_config(context);

	if (!lql_fetch_request_references_column(request, LRS_LQL_PAGE_CONTENT))
		return FALSE;
	if (!lrs_config_get_bool(config, "reader.enabled"))
		return FALSE;
	return !lrs_config_get_bool(config, "server.public") || lrs_config_get_bool(config, "reader.allow_public");
}

static void
on_page_read(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	ReadSlot *slot = user_data;
	GTask *task = slot->task;
	ReadPages *r = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) page = lrs_reader_read_finish(LRS_CONTEXT(source), result, &error);

	if (page != NULL) {
		lql_record_take(slot->row, LRS_LQL_PAGE_CONTENT, lrs_lql_value_from_json(page, LQL_VALUE_TYPE_ANY));
	} else if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
		g_autofree gchar *warning = g_strdup_printf("page_content: %s: %s", slot->url, error->message);

		lrs_lql_executor_add_warning(r->executor, warning);
	}
	lql_record_unref(slot->row);
	g_free(slot->url);
	g_free(slot);
	if (--r->pending == 0)
		g_task_return_pointer(task, lql_table_ref(r->table), (GDestroyNotify)lql_table_unref);
	g_object_unref(task);
}

/**
 * lrs_lql_read_pages_async:
 * @context: the context
 * @request: the fetch the rows answer
 * @table: rows with "url" and page_content columns; they are filled in place
 * @cancellable: (nullable): a #GCancellable
 * @callback: completion callback
 * @user_data: data for @callback
 *
 * Fills page_content for the first reader.max_pages rows a site adapter
 * reads, when @request's query names page_content (see the top of this
 * section). Sources of result rows call it before returning their table.
 */
void
lrs_lql_read_pages_async(
	LrsContext           *context,
	LqlFetchRequest      *request,
	LqlTable             *table,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	LrsConfig *config = lrs_context_get_config(context);
	g_autoptr(GTask) task = g_task_new(context, cancellable, callback, user_data);
	ReadPages *r = g_new0(ReadPages, 1);
	guint max = (guint)lrs_config_get_int(config, "reader.max_pages");
	guint started = 0;
	guint i;

	g_task_set_source_tag(task, lrs_lql_read_pages_async);
	r->table = lql_table_ref(table);
	r->executor = lql_fetch_request_get_executor(request);
	g_task_set_task_data(task, r, read_pages_free);

	/* the rows to read; none when the query does not want them or the
	 * rows came from a confidential engine */
	r->pending = 1;
	if (pages_wanted(context, request) && !lrs_lql_executor_is_confidential(r->executor)) {
		for (i = 0; i < lql_table_get_n_rows(table) && started < max; i++) {
			LqlRecord *row = lql_table_get_row(table, i);
			LqlValue *url = lql_record_get(row, "url");
			ReadSlot *slot;

			if (url == NULL || lql_value_get_value_type(url) != LQL_VALUE_TYPE_STRING ||
			    !lrs_reader_can_read(config, lql_value_get_string(url)))
				continue;
			slot = g_new0(ReadSlot, 1);
			slot->task = g_object_ref(task);
			slot->row = lql_record_ref(row);
			slot->url = g_strdup(lql_value_get_string(url));
			r->pending++;
			started++;
			lrs_reader_read_async(context, slot->url, LRS_READER_FLAG_NONE, cancellable, on_page_read, slot);
		}
	}
	/* the reference the loop held */
	if (--r->pending == 0)
		g_task_return_pointer(task, lql_table_ref(table), (GDestroyNotify)lql_table_unref);
}

/**
 * lrs_lql_read_pages_finish:
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the table, page_content filled
 */
LqlTable *
lrs_lql_read_pages_finish(
	GAsyncResult  *result,
	GError       **error
){
	return g_task_propagate_pointer(G_TASK(result), error);
}

/**
 * lrs_lql_read_pages_extra_time_ms:
 * @context: the context
 * @request: the fetch about to start
 *
 * What a source that calls lrs_lql_read_pages_async() asks the run's time
 * limit to grow by: one reader.timeout_ms (pages are read in parallel)
 * when the query names page_content, else nothing. From configuration
 * only, as LQL requires.
 *
 * Returns: the extra milliseconds
 */
gint64
lrs_lql_read_pages_extra_time_ms(
	LrsContext       *context,
	LqlFetchRequest  *request
){
	if (!pages_wanted(context, request))
		return 0;
	return lrs_config_get_int(lrs_context_get_config(context), "reader.timeout_ms");
}

/* ------------------------------------------------------------------------ */
/* The search source                                                        */
/* ------------------------------------------------------------------------ */

#define LRS_TYPE_LQL_SEARCH_SOURCE (lrs_lql_search_source_get_type())
G_DECLARE_FINAL_TYPE(LrsLqlSearchSource, lrs_lql_search_source, LRS, LQL_SEARCH_SOURCE, GObject)

struct _LrsLqlSearchSource
{
	GObject      parent_instance;

	LrsContext  *context;   /* borrowed: the context owns the environment */
};

static void lrs_lql_search_source_iface_init(LqlSourceInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LrsLqlSearchSource, lrs_lql_search_source, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LQL_TYPE_SOURCE, lrs_lql_search_source_iface_init))

static void
lrs_lql_search_source_class_init(LrsLqlSearchSourceClass *klass)
{
	(void)klass;
}

static void
lrs_lql_search_source_init(LrsLqlSearchSource *self)
{
	(void)self;
}

/* The columns of a search row, in the order rows carry them. */
static const struct
{
	const gchar   *name;
	LqlValueType   type;
	const gchar   *description;
} search_columns[] = {
	{ "url", LQL_VALUE_TYPE_STRING, "the result's address" },
	{ "title", LQL_VALUE_TYPE_STRING, "its title" },
	{ "snippet", LQL_VALUE_TYPE_STRING, "the engines' description of it" },
	{ "host", LQL_VALUE_TYPE_STRING, "the URL's host, lower case" },
	{ "url_path", LQL_VALUE_TYPE_STRING, "the URL's path" },
	{ "category", LQL_VALUE_TYPE_STRING, "web, images, videos, news or code" },
	{ "engines", LQL_VALUE_TYPE_ARRAY, "ids of the engines that returned it" },
	{ "engine_count", LQL_VALUE_TYPE_INT, "how many engines returned it" },
	{ "position", LQL_VALUE_TYPE_INT, "its best position in an engine's list (1 is first)" },
	{ "score", LQL_VALUE_TYPE_DOUBLE, "the merged ranking score" },
	{ "published", LQL_VALUE_TYPE_TIMESTAMP, "when it was published; NULL if unknown" },
	{ "author", LQL_VALUE_TYPE_STRING, "its author, when an engine knows" },
	{ "thumbnail", LQL_VALUE_TYPE_STRING, "a thumbnail URL" },
	{ "relevance", LQL_VALUE_TYPE_DOUBLE, "the decide module's relevance, 0 to 1; NULL when not scored" },
	{ "extra", LQL_VALUE_TYPE_RECORD, "engine-specific fields (stars, language, forks, ...)" },
	{ LRS_LQL_PAGE_CONTENT, LQL_VALUE_TYPE_RECORD,
	  "the page read by a site adapter (Wikipedia, Stack Overflow, recipes, ...): kind, title, summary, "
	  "facts, sections and per-kind members; read only when the query names this column, for the first "
	  "reader.max_pages rows a site adapter knows; NULL otherwise" },
};

static const gchar *
search_source_get_name(
	LqlSource  *source
){
	(void)source;
	return LRS_LQL_SEARCH_COMMAND;
}

/**
 * lrs_lql_search_columns:
 *
 * Returns: (transfer container) (element-type LqlColumn): the columns of a
 *   search row, in order
 */
GPtrArray *
lrs_lql_search_columns(void)
{
	GPtrArray *columns = g_ptr_array_new_with_free_func((GDestroyNotify)lql_column_unref);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(search_columns); i++)
		g_ptr_array_add(columns, lql_column_new(search_columns[i].name, search_columns[i].type,
		                                        search_columns[i].description));
	return columns;
}

/**
 * lrs_lql_search_table_new:
 *
 * Returns: (transfer full): an empty table with the search row columns
 */
LqlTable *
lrs_lql_search_table_new(void)
{
	LqlTable *table = lql_table_new();
	guint i;

	for (i = 0; i < G_N_ELEMENTS(search_columns); i++)
		lql_table_add_column(table, search_columns[i].name, search_columns[i].type);
	return table;
}

static GPtrArray *
search_source_get_columns(
	LqlSource  *source
){
	(void)source;
	return lrs_lql_search_columns();
}

/* The named parameters of `search`, for completion, hover and descriptions. */
static GPtrArray *
search_source_get_parameters(
	LqlSource  *source
){
	static const struct { const gchar *name; LqlValueType type; const gchar *description; } params[] = {
		{ "category", LQL_VALUE_TYPE_STRING, "WEB, IMAGES, VIDEOS, NEWS or CODE" },
		{ "engines", LQL_VALUE_TYPE_ARRAY, "only these engines: [\"github\", \"gitlab\"] or \"a,b\"" },
		{ "page", LQL_VALUE_TYPE_INT, "the results page, 1 to 50" },
		{ "language", LQL_VALUE_TYPE_STRING, "a language tag, e.g. \"de\"" },
		{ "safesearch", LQL_VALUE_TYPE_STRING, "off, moderate or strict" },
		{ "time_range", LQL_VALUE_TYPE_STRING, "day, week, month or year" },
		{ "limit", LQL_VALUE_TYPE_INT, "results kept after merging, 1 to 100" },
	};
	GPtrArray *out = g_ptr_array_new_with_free_func((GDestroyNotify)lql_column_unref);
	guint i;

	(void)source;
	for (i = 0; i < G_N_ELEMENTS(params); i++)
		g_ptr_array_add(out, lql_column_new(params[i].name, params[i].type, params[i].description));
	return out;
}

static LqlPushdown
search_source_classify_predicate(
	LqlSource        *source,
	LqlFetchRequest  *request,
	LqlNode          *predicate
){
	g_autoptr(GPtrArray) before = request_constraints(request);
	g_autoptr(GPtrArray) mapped = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_constraint_unref);

	(void)source;
	if (!map_conjunct(request, predicate, 1, mapped))
		return LQL_PUSHDOWN_NONE;
	/* a query carries at most LRS_QUERY_MAX_CONSTRAINTS; the rest stay
	 * local filters */
	if (before->len + mapped->len > LRS_QUERY_MAX_CONSTRAINTS)
		return LQL_PUSHDOWN_NONE;
	return LQL_PUSHDOWN_EXACT;
}

static gboolean
search_source_accepts_limit(
	LqlSource        *source,
	LqlFetchRequest  *request
){
	gint64 limit = lql_fetch_request_get_limit(request);

	(void)source;
	/* engines return a page of results; a larger limit is the executor's */
	return limit > 0 && limit <= 100;
}

/* A string parameter, or NULL; an error when it is set to anything else. */
static gboolean
param_string(
	LqlFetchRequest  *request,
	const gchar      *name,
	const gchar     **out_text,
	GError          **error
){
	LqlValue *value = lql_fetch_request_get_param(request, name);

	*out_text = NULL;
	if (value == NULL || lql_value_is_null(value))
		return TRUE;
	if (lql_value_get_value_type(value) != LQL_VALUE_TYPE_STRING) {
		g_set_error(error, LQL_ERROR, LQL_ERROR_ARGUMENT, "search: %s: must be a String", name);
		return FALSE;
	}
	*out_text = lql_value_get_string(value);
	return TRUE;
}

/* The engines parameter: an Array of Strings or one comma-separated String. */
static gboolean
param_engines(
	LqlFetchRequest  *request,
	GStrv            *out_engines,
	GError          **error
){
	LqlValue *value = lql_fetch_request_get_param(request, "engines");
	g_autoptr(GStrvBuilder) builder = g_strv_builder_new();

	*out_engines = NULL;
	if (value == NULL || lql_value_is_null(value))
		return TRUE;
	if (lql_value_get_value_type(value) == LQL_VALUE_TYPE_STRING) {
		g_auto(GStrv) parts = g_strsplit(lql_value_get_string(value), ",", -1);
		guint i;

		for (i = 0; parts[i] != NULL; i++) {
			if (*g_strstrip(parts[i]) != '\0')
				g_strv_builder_add(builder, parts[i]);
		}
	} else if (lql_value_get_value_type(value) == LQL_VALUE_TYPE_ARRAY) {
		GPtrArray *items = lql_value_get_array(value);
		guint i;

		for (i = 0; i < items->len; i++) {
			LqlValue *item = g_ptr_array_index(items, i);

			if (lql_value_get_value_type(item) != LQL_VALUE_TYPE_STRING) {
				g_set_error_literal(error, LQL_ERROR, LQL_ERROR_ARGUMENT,
				                    "search: engines: must be an Array of Strings");
				return FALSE;
			}
			g_strv_builder_add(builder, lql_value_get_string(item));
		}
	} else {
		g_set_error_literal(error, LQL_ERROR, LQL_ERROR_ARGUMENT,
		                    "search: engines: must be an Array of Strings or a comma-separated String");
		return FALSE;
	}
	*out_engines = g_strv_builder_end(builder);
	return TRUE;
}

/* The LrsQuery a search stage runs: the run's base query (or a fresh one),
 * the stage's text and parameters, and the constraints of every conjunct
 * classified EXACT. */
static LrsQuery *
build_query(
	LqlFetchRequest  *request,
	LrsQuery         *base,
	GError          **error
){
	static const gchar * const known[] = {
		"category", "engines", "page", "language", "safesearch", "time_range", "limit", NULL
	};
	g_autoptr(LrsQuery) query = NULL;
	g_autoptr(GPtrArray) constraints = NULL;
	g_auto(GStrv) names = lql_fetch_request_list_params(request);
	g_auto(GStrv) engines = NULL;
	const gchar *text;
	LqlValue *value;
	gint64 limit;
	guint i;

	/* the text: one String argument */
	if (lql_fetch_request_get_n_args(request) != 1 ||
	    lql_value_get_value_type(lql_fetch_request_get_arg(request, 0)) != LQL_VALUE_TYPE_STRING) {
		g_set_error_literal(error, LQL_ERROR, LQL_ERROR_ARGUMENT,
		                    "search: takes one String, the query text: search \"gtk tutorial\"");
		return NULL;
	}
	for (i = 0; names != NULL && names[i] != NULL; i++) {
		if (!g_strv_contains(known, names[i])) {
			g_set_error(error, LQL_ERROR, LQL_ERROR_ARGUMENT,
			            "search: unknown parameter %s (known: category, engines, page, language, "
			            "safesearch, time_range, limit)", names[i]);
			return NULL;
		}
	}
	text = lql_value_get_string(lql_fetch_request_get_arg(request, 0));
	if (base != NULL) {
		query = lrs_query_copy(base);
		lrs_query_set_text(query, text);
	} else {
		query = lrs_query_new(text);
	}

	/* category, safesearch, time_range, language */
	if (!param_string(request, "category", &text, error))
		return NULL;
	if (text != NULL && !lrs_category_from_string(text, &query->category)) {
		g_set_error(error, LQL_ERROR, LQL_ERROR_ARGUMENT,
		            "search: category: unknown \"%s\" (WEB, IMAGES, VIDEOS, NEWS or CODE)", text);
		return NULL;
	}
	if (!param_string(request, "safesearch", &text, error))
		return NULL;
	if (text != NULL && !lrs_safesearch_from_string(text, &query->safesearch)) {
		g_set_error(error, LQL_ERROR, LQL_ERROR_ARGUMENT,
		            "search: safesearch: unknown \"%s\" (off, moderate or strict)", text);
		return NULL;
	}
	if (!param_string(request, "time_range", &text, error))
		return NULL;
	if (text != NULL && !lrs_time_range_from_string(text, &query->time_range)) {
		g_set_error(error, LQL_ERROR, LQL_ERROR_ARGUMENT,
		            "search: time_range: unknown \"%s\" (day, week, month or year)", text);
		return NULL;
	}
	if (!param_string(request, "language", &text, error))
		return NULL;
	if (text != NULL)
		lrs_query_set_language(query, text);

	/* engines */
	if (!param_engines(request, &engines, error))
		return NULL;
	if (engines != NULL)
		lrs_query_set_engines(query, (const gchar * const *)engines);

	/* page and limit */
	value = lql_fetch_request_get_param(request, "page");
	if (value != NULL && !lql_value_is_null(value)) {
		if (lql_value_get_value_type(value) != LQL_VALUE_TYPE_INT || lql_value_get_int(value) < 1 ||
		    lql_value_get_int(value) > 50) {
			g_set_error_literal(error, LQL_ERROR, LQL_ERROR_ARGUMENT, "search: page: must be an Int from 1 to 50");
			return NULL;
		}
		query->page = (guint)lql_value_get_int(value);
	}
	value = lql_fetch_request_get_param(request, "limit");
	if (value != NULL && !lql_value_is_null(value)) {
		if (lql_value_get_value_type(value) != LQL_VALUE_TYPE_INT || lql_value_get_int(value) < 1 ||
		    lql_value_get_int(value) > 100) {
			g_set_error_literal(error, LQL_ERROR, LQL_ERROR_ARGUMENT, "search: limit: must be an Int from 1 to 100");
			return NULL;
		}
		query->limit = (guint)lql_value_get_int(value);
	}
	limit = lql_fetch_request_get_limit(request);
	if (limit > 0 && limit <= 100 && (query->limit == 0 || (guint)limit < query->limit))
		query->limit = (guint)limit;

	/* constraints from the pushed filters */
	constraints = request_constraints(request);
	for (i = 0; i < constraints->len; i++)
		lrs_query_add_constraint(query, g_ptr_array_index(constraints, i));
	/* operators typed in the search text too, as the search service does,
	 * so explain shows what a run sends */
	lrs_query_extract_operators(query);

	if (!lrs_query_validate(query, error))
		return NULL;
	return g_steal_pointer(&query);
}

/* Explain: every engine the search would ask and the query text it gets;
 * constraints an engine cannot express are marked "checked locally". */
static gchar *
search_source_explain(
	LqlSource        *source,
	LqlFetchRequest  *request
){
	LrsLqlSearchSource *self = LRS_LQL_SEARCH_SOURCE(source);
	LqlExecutor *executor = lql_fetch_request_get_executor(request);
	RunState *run = executor != NULL ? run_state_get(executor) : g_private_get(&explaining);
	g_autoptr(GError) error = NULL;
	g_autoptr(LrsQuery) query = build_query(request, run != NULL ? run->base : NULL, &error);
	g_autoptr(LrsSearchService) service = NULL;
	g_autoptr(GPtrArray) engines = NULL;
	GString *out;
	guint i;
	guint j;

	if (query == NULL)
		return g_strdup_printf("search: %s", error->message);
	out = g_string_new(NULL);
	g_string_append_printf(out, "search: \"%s\", category %s, page %u", query->text,
	                       lrs_category_to_string(query->category), query->page);
	if (query->limit > 0)
		g_string_append_printf(out, ", limit %u", query->limit);
	g_string_append_c(out, '\n');
	for (i = 0; query->constraints != NULL && i < query->constraints->len; i++) {
		g_autofree gchar *text = lrs_constraint_to_string(g_ptr_array_index(query->constraints, i));
		guint group = lrs_constraint_get_group(g_ptr_array_index(query->constraints, i));

		if (group != 0)
			g_string_append_printf(out, "  constraint %s (or group %u)\n", text, group);
		else
			g_string_append_printf(out, "  constraint %s\n", text);
	}

	/* per engine: the rendered query, or which constraints it leaves */
	service = lrs_search_service_new(self->context);
	engines = lrs_search_service_select_engines(service, query, NULL);
	if (engines->len == 0)
		g_string_append(out, "  no engine serves this search\n");
	for (i = 0; i < engines->len; i++) {
		LrsEngine *engine = g_ptr_array_index(engines, i);
		g_autoptr(GString) local = g_string_new(NULL);

		for (j = 0; query->constraints != NULL && j < query->constraints->len; j++) {
			LrsConstraint *c = g_ptr_array_index(query->constraints, j);

			if (!lrs_engine_applies_constraint(engine, c)) {
				g_autofree gchar *text = lrs_constraint_to_string(c);

				g_string_append_printf(local, "%s%s", local->len > 0 ? ", " : "", text);
			}
		}
		if (LRS_IS_DECLARATIVE_ENGINE(engine)) {
			g_autofree gchar *rendered = lrs_declarative_engine_render_query(LRS_DECLARATIVE_ENGINE(engine), query);

			g_string_append_printf(out, "  %-14s %s", lrs_engine_get_id(engine), rendered);
		} else {
			g_string_append_printf(out, "  %-14s (module engine) %s", lrs_engine_get_id(engine), query->text);
		}
		if (local->len > 0)
			g_string_append_printf(out, "    [checked locally: %s]", local->str);
		g_string_append_c(out, '\n');
	}
	if (out->len > 0 && out->str[out->len - 1] == '\n')
		g_string_truncate(out, out->len - 1);
	return g_string_free(out, FALSE);
}

/* An extra's text as a value: Int or Double when it is entirely a number,
 * otherwise the String. */
static LqlValue *
infer_extra(
	const gchar  *text
){
	gchar *end = NULL;
	gint64 i;
	gdouble d;

	if (text == NULL)
		return lql_value_new_null();
	if (*text != '\0' && !g_ascii_isspace(*text)) {
		errno = 0;
		i = g_ascii_strtoll(text, &end, 10);
		if (errno == 0 && end != NULL && *end == '\0')
			return lql_value_new_int(i);
		d = g_ascii_strtod(text, &end);
		if (end != NULL && *end == '\0' && isfinite(d))
			return lql_value_new_double(d);
	}
	return lql_value_new_string(text);
}

static LqlValue *
nullable_string(
	const gchar  *text
){
	return text != NULL && *text != '\0' ? lql_value_new_string(text) : lql_value_new_null();
}

/**
 * lrs_lql_search_row:
 * @result: a result
 *
 * The row the search source makes of a result; see
 * lrs_lql_search_columns() for the columns. Sources of results (the
 * personal index) use it so their rows work with the same predicates.
 *
 * Returns: (transfer full): the row
 */
LqlRecord *
lrs_lql_search_row(
	LrsResult  *result
){
	LqlRecord *row = lql_record_new();
	g_autoptr(GUri) uri = g_uri_parse(result->url, G_URI_FLAGS_NONE, NULL);
	g_autoptr(GPtrArray) engines = g_ptr_array_new_with_free_func((GDestroyNotify)lql_value_unref);
	g_autoptr(LqlRecord) extra = lql_record_new();
	g_autoptr(GList) keys = NULL;
	GList *l;
	gint64 published;
	guint i;

	lql_record_take(row, "url", lql_value_new_string(result->url));
	lql_record_take(row, "title", nullable_string(result->title));
	lql_record_take(row, "snippet", nullable_string(result->snippet));
	if (uri != NULL && g_uri_get_host(uri) != NULL) {
		g_autofree gchar *host = g_ascii_strdown(g_uri_get_host(uri), -1);

		lql_record_take(row, "host", lql_value_new_string(host));
		lql_record_take(row, "url_path", lql_value_new_string(g_uri_get_path(uri)));
	} else {
		lql_record_take(row, "host", lql_value_new_null());
		lql_record_take(row, "url_path", lql_value_new_null());
	}
	lql_record_take(row, "category", lql_value_new_string(lrs_category_to_string(result->category)));
	for (i = 0; result->engines != NULL && i < result->engines->len; i++)
		g_ptr_array_add(engines, lql_value_new_string(g_ptr_array_index(result->engines, i)));
	lql_record_take(row, "engines", lql_value_new_array(engines));
	lql_record_take(row, "engine_count", lql_value_new_int(engines->len));
	lql_record_take(row, "position", lql_value_new_int(result->position));
	lql_record_take(row, "score", lql_value_new_double(result->score));
	lql_record_take(row, "published", lrs_result_get_published_time(result, &published)
	                ? lql_value_new_timestamp(published) : lql_value_new_null());
	lql_record_take(row, "author", nullable_string(result->author));
	lql_record_take(row, "thumbnail", nullable_string(result->thumbnail));
	lql_record_take(row, "relevance", result->relevance >= 0.0 ? lql_value_new_double(result->relevance)
	                                                            : lql_value_new_null());

	/* extras in name order, so rows and output are stable */
	keys = g_list_sort(g_hash_table_get_keys(result->extra), (GCompareFunc)strcmp);
	for (l = keys; l != NULL; l = l->next)
		lql_record_take(extra, l->data, infer_extra(g_hash_table_lookup(result->extra, l->data)));
	lql_record_take(row, "extra", lql_value_new_record(extra));
	lql_record_take(row, LRS_LQL_PAGE_CONTENT, lql_value_new_null());
	return row;
}

typedef struct
{
	RunState         *run;       /* borrowed: owned by the executor, which outlives the fetch */
	LrsContext       *context;   /* borrowed */
	LqlFetchRequest  *request;
} FetchData;

static void
fetch_data_free(
	gpointer  data
){
	FetchData *d = data;

	if (d->request != NULL)
		lql_fetch_request_unref(d->request);
	g_free(d);
}

static void
on_pages_read(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	g_autoptr(GTask) task = user_data;
	g_autoptr(GError) error = NULL;
	LqlTable *table;

	(void)source;
	table = lrs_lql_read_pages_finish(result, &error);
	if (table == NULL) {
		g_task_return_error(task, g_steal_pointer(&error));
		return;
	}
	g_task_return_pointer(task, table, (GDestroyNotify)lql_table_unref);
}

static void
on_search_done(
	GObject       *object,
	GAsyncResult  *result,
	gpointer       user_data
){
	g_autoptr(GTask) task = user_data;
	FetchData *data = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(LrsSearchResponse) response = NULL;
	g_autoptr(LqlTable) table = NULL;
	GCancellable *cancellable;
	guint i;

	response = lrs_search_service_search_finish(LRS_SEARCH_SERVICE(object), result, &error);
	if (response == NULL) {
		g_task_return_new_error(task, LQL_ERROR, LQL_ERROR_SOURCE, "search: %s", error->message);
		return;
	}
	if (data->run != NULL) {
		g_ptr_array_add(data->run->responses, lrs_search_response_ref(response));
		if (response->query->confidential)
			data->run->confidential = TRUE;
	}
	if (response->redirect != NULL) {
		g_task_return_new_error(task, LQL_ERROR, LQL_ERROR_SOURCE,
		                        "search: the query is a redirecting bang (to %s); LQL needs results",
		                        response->redirect);
		return;
	}

	table = lrs_lql_search_table_new();
	for (i = 0; i < response->results->len; i++)
		lql_table_take_row(table, lrs_lql_search_row(g_ptr_array_index(response->results, i)));
	/* page_content, when the query names it; never for confidential rows */
	if (response->query->confidential) {
		g_task_return_pointer(task, g_steal_pointer(&table), (GDestroyNotify)lql_table_unref);
		return;
	}
	cancellable = g_task_get_cancellable(task);
	lrs_lql_read_pages_async(data->context, data->request, table, cancellable, on_pages_read, g_steal_pointer(&task));
}

static void
search_source_fetch_async(
	LqlSource            *source,
	LqlFetchRequest      *request,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	LrsLqlSearchSource *self = LRS_LQL_SEARCH_SOURCE(source);
	g_autoptr(GTask) task = g_task_new(source, cancellable, callback, user_data);
	g_autoptr(GError) error = NULL;
	g_autoptr(LrsQuery) query = NULL;
	g_autoptr(LrsSearchService) service = NULL;
	FetchData *data = g_new0(FetchData, 1);

	g_task_set_source_tag(task, search_source_fetch_async);
	g_task_set_task_data(task, data, fetch_data_free);
	data->run = run_state_get(lql_fetch_request_get_executor(request));
	data->context = self->context;
	data->request = lql_fetch_request_ref(request);
	query = build_query(request, data->run != NULL ? data->run->base : NULL, &error);
	if (query == NULL) {
		g_task_return_error(task, g_steal_pointer(&error));
		return;
	}
	service = lrs_search_service_new(self->context);
	lrs_search_service_search_async(service, query, data->run != NULL ? data->run->lens : NULL, cancellable,
	                                on_search_done, g_steal_pointer(&task));
}

/* Reading result pages adds one reader deadline, when the query wants them. */
static gint64
search_source_get_extra_time_ms(
	LqlSource        *source,
	LqlFetchRequest  *request
){
	return lrs_lql_read_pages_extra_time_ms(LRS_LQL_SEARCH_SOURCE(source)->context, request);
}

static LqlTable *
search_source_fetch_finish(
	LqlSource     *source,
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, source), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
lrs_lql_search_source_iface_init(LqlSourceInterface *iface)
{
	iface->get_name = search_source_get_name;
	iface->get_columns = search_source_get_columns;
	iface->get_parameters = search_source_get_parameters;
	iface->classify_predicate = search_source_classify_predicate;
	iface->accepts_limit = search_source_accepts_limit;
	iface->explain = search_source_explain;
	iface->fetch_async = search_source_fetch_async;
	iface->fetch_finish = search_source_fetch_finish;
	iface->get_extra_time_ms = search_source_get_extra_time_ms;
}

/* ------------------------------------------------------------------------ */
/* The predicate functions, evaluated locally                               */
/* ------------------------------------------------------------------------ */

static const gchar *
row_string(
	LqlRecord    *row,
	const gchar  *name
){
	LqlValue *value = row != NULL ? lql_record_get(row, name) : NULL;

	return value != NULL && lql_value_get_value_type(value) == LQL_VALUE_TYPE_STRING
		? lql_value_get_string(value) : NULL;
}

/* site("gnome.org"), filetype("pdf"), ... on the current row: the same
 * test the search service applies to results no engine vouched for. */
static LqlValue *
predicate_call(
	LqlFunctionCall  *call,
	gpointer          user_data,
	GError          **error
){
	const PredicateInfo *info = user_data;
	LqlRecord *row = lql_function_call_get_row(call);
	LqlValue *arg = lql_function_call_get_arg(call, 0);
	LqlValue *published;
	LqlValue *extra_value;
	g_autoptr(LrsConstraint) c = NULL;
	g_autoptr(GHashTable) extra = NULL;
	gboolean known = FALSE;
	gboolean matches;

	(void)error;
	if (lql_value_is_null(arg))
		return lql_value_new_null();
	c = lrs_constraint_new(info->kind, lql_value_get_string(arg));

	/* the row's extras as text, for completeness of the field set */
	extra = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, g_free);
	extra_value = row != NULL ? lql_record_get(row, "extra") : NULL;
	if (extra_value != NULL && lql_value_get_value_type(extra_value) == LQL_VALUE_TYPE_RECORD) {
		LqlRecord *record = lql_value_get_record(extra_value);
		guint i;

		for (i = 0; i < lql_record_get_n_fields(record); i++) {
			LqlValue *v = lql_record_get_field_value(record, i);

			if (!lql_value_is_null(v))
				g_hash_table_insert(extra, (gpointer)lql_record_get_field_name(record, i), lql_value_to_string(v));
		}
	}
	published = row != NULL ? lql_record_get(row, "published") : NULL;
	matches = lrs_constraint_matches_fields(c, row_string(row, "url"), row_string(row, "title"),
	                                        row_string(row, "snippet"),
	                                        published != NULL &&
	                                        lql_value_get_value_type(published) == LQL_VALUE_TYPE_TIMESTAMP
	                                        ? lql_value_get_timestamp(published) : G_MININT64,
	                                        extra, &known);
	return known ? lql_value_new_boolean(matches) : lql_value_new_null();
}

static void
register_predicates(
	LqlEnvironment  *environment
){
	static const LqlValueType args[] = { LQL_VALUE_TYPE_STRING };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(predicates); i++) {
		g_autoptr(LqlFunction) f = lql_function_new_scalar(predicates[i].name, LQL_VALUE_TYPE_BOOLEAN, predicate_call,
		                                                   (gpointer)&predicates[i], NULL);
		g_autofree gchar *signature = g_strdup_printf("%s(text: String) -> Boolean", predicates[i].name);
		g_autoptr(GError) error = NULL;

		lql_function_set_arguments(f, 1, 1, args, 1);
		lql_function_set_flags(f, LQL_FUNCTION_FLAG_NEEDS_ROW);
		lql_function_set_doc(f, signature, predicates[i].description);
		lql_function_set_category(f, "search");
		if (!lql_environment_register_function(environment, f, &error))
			g_warning("lql: %s", error->message);
	}
}

/* ------------------------------------------------------------------------ */
/* The environment                                                          */
/* ------------------------------------------------------------------------ */

/**
 * lrs_lql_environment_new:
 * @context: the context searches run in; it must outlive the environment
 *
 * Builds the LQL environment of @context: the built-in functions and
 * commands, the constants WEB, IMAGES, VIDEOS, NEWS and CODE, the `search`
 * and `read` source commands, the search predicate functions (site, filetype, intitle,
 * inurl, intext, phrase), the functions and sources active modules
 * contribute, and the limits of the lql configuration section.
 *
 * Most callers want lrs_context_get_lql_environment(), which keeps one.
 *
 * Returns: (transfer full): the environment
 */
LqlEnvironment *
lrs_lql_environment_new(
	LrsContext  *context
){
	static const struct { const gchar *name; LrsCategory category; } categories[] = {
		{ "WEB", LRS_CATEGORY_WEB }, { "IMAGES", LRS_CATEGORY_IMAGES }, { "VIDEOS", LRS_CATEGORY_VIDEOS },
		{ "NEWS", LRS_CATEGORY_NEWS }, { "CODE", LRS_CATEGORY_CODE },
	};
	LqlEnvironment *environment;
	LrsLqlSearchSource *search;
	LrsConfig *config;
	g_autoptr(GPtrArray) providers = NULL;
	g_autoptr(GPtrArray) sources = NULL;
	g_autoptr(GPtrArray) source_providers = NULL;
	guint i;

	g_return_val_if_fail(LRS_IS_CONTEXT(context), NULL);
	config = lrs_context_get_config(context);
	environment = lql_environment_new();

	/* constants */
	for (i = 0; i < G_N_ELEMENTS(categories); i++) {
		g_autoptr(LqlValue) value = lql_value_new_string(lrs_category_to_string(categories[i].category));

		(void)lql_environment_set_constant(environment, categories[i].name, value, NULL);
	}

	/* the search source and predicates */
	search = g_object_new(LRS_TYPE_LQL_SEARCH_SOURCE, NULL);
	search->context = context;
	(void)lql_environment_register_source_command(environment, LRS_LQL_SEARCH_COMMAND, LQL_SOURCE(search), NULL);
	g_object_unref(search);
	register_predicates(environment);

	/* read "url": the reader as a source */
	{
		g_autoptr(LqlSource) read = lrs_lql_read_source_new(context);

		(void)lql_environment_register_source_command(environment, LRS_LQL_READ_COMMAND, read, NULL);
	}

	/* what modules contribute: functions, and sources for "fetch NAME" */
	providers = lrs_module_manager_get_implementors(lrs_context_get_modules(context), LQL_TYPE_FUNCTION_PROVIDER);
	for (i = 0; i < providers->len; i++) {
		g_autoptr(GError) error = NULL;

		if (!lql_environment_add_function_provider(environment, g_ptr_array_index(providers, i), &error))
			g_warning("lql: module %s: %s", lrs_module_get_name(g_ptr_array_index(providers, i)), error->message);
	}
	sources = lrs_module_manager_get_implementors(lrs_context_get_modules(context), LQL_TYPE_SOURCE);
	for (i = 0; i < sources->len; i++) {
		g_autoptr(GError) error = NULL;

		if (!lql_environment_register_source(environment, g_ptr_array_index(sources, i), &error))
			g_warning("lql: module %s: %s", lrs_module_get_name(g_ptr_array_index(sources, i)), error->message);
	}
	/* families of sources, and source commands of their own ("research") */
	source_providers = lrs_module_manager_get_implementors(lrs_context_get_modules(context),
	                                                       LQL_TYPE_SOURCE_PROVIDER);
	for (i = 0; i < source_providers->len; i++) {
		g_autoptr(GError) error = NULL;

		if (!lql_environment_add_source_provider(environment, g_ptr_array_index(source_providers, i), &error))
			g_warning("lql: module %s: %s", lrs_module_get_name(g_ptr_array_index(source_providers, i)),
			          error->message);
	}

	/* limits */
	lql_environment_set_limit(environment, LQL_LIMIT_MAX_QUERY_CHARS, lrs_config_get_int(config, "lql.max_query_chars"));
	lql_environment_set_limit(environment, LQL_LIMIT_MAX_STAGES, lrs_config_get_int(config, "lql.max_stages"));
	lql_environment_set_limit(environment, LQL_LIMIT_MAX_ROWS, lrs_config_get_int(config, "lql.max_rows"));
	lql_environment_set_limit(environment, LQL_LIMIT_TIMEOUT_MS, lrs_config_get_int(config, "lql.timeout_ms"));
	lql_environment_set_limit(environment, LQL_LIMIT_MAX_BYTES, lrs_config_get_int(config, "lql.max_bytes"));
	return environment;
}

/* ------------------------------------------------------------------------ */
/* Recognising LQL in a search box                                          */
/* ------------------------------------------------------------------------ */

/**
 * lrs_lql_quote:
 * @text: any text
 *
 * Returns: (transfer full): @text as an LQL string literal
 */
gchar *
lrs_lql_quote(
	const gchar  *text
){
	GString *out = g_string_new("\"");
	const gchar *p;

	for (p = text != NULL ? text : ""; *p != '\0'; p++) {
		switch (*p) {
		case '"':  g_string_append(out, "\\\""); break;
		case '\\': g_string_append(out, "\\\\"); break;
		case '\n': g_string_append(out, "\\n"); break;
		case '\t': g_string_append(out, "\\t"); break;
		default:   g_string_append_c(out, *p); break;
		}
	}
	g_string_append_c(out, '"');
	return g_string_free(out, FALSE);
}

/* The word starting at @p (after blanks): [a-z_][a-z0-9_]*; NULL if none. */
static gchar *
word_at(
	const gchar  *p,
	const gchar **out_end
){
	const gchar *start;

	while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
		p++;
	start = p;
	if (!(g_ascii_islower(*p) || *p == '_'))
		return NULL;
	while (g_ascii_islower(*p) || g_ascii_isdigit(*p) || *p == '_')
		p++;
	if (out_end != NULL)
		*out_end = p;
	return g_strndup(start, p - start);
}

/* Whether @word starts a pipeline: a source command or a reserved source
 * (fetch, data). */
static gboolean
is_source_word(
	LqlEnvironment  *environment,
	const gchar     *word
){
	return word != NULL && (strcmp(word, "fetch") == 0 || strcmp(word, "data") == 0 ||
	                        lql_environment_lookup_source_command(environment, word) != NULL);
}

/* The first "|" in text[from, to) followed by a known, non-source command
 * and a word boundary: the pipe shorthand's split point, or NULL. */
static const gchar *
find_shorthand_pipe(
	LqlEnvironment  *environment,
	const gchar     *from,
	const gchar     *to
){
	const gchar *p;

	for (p = from; p < to; p++) {
		const gchar *end = NULL;
		g_autofree gchar *word = NULL;

		if (*p != '|')
			continue;
		word = word_at(p + 1, &end);
		if (word == NULL || end > to || is_source_word(environment, word) ||
		    !lql_environment_is_command_name(environment, word))
			continue;
		if (end < to && *end != ' ' && *end != '\t' && *end != '\n' && *end != '\r' && *end != '|')
			continue;
		return p;
	}
	return NULL;
}

/**
 * lrs_lql_split:
 * @environment: the environment whose commands are recognised
 * @text: what was typed
 * @expected: %TRUE where LQL is expected (`query`, /query, /api/v1/query):
 *   a query starting with a source is taken as written and anything else
 *   unrecognised is returned as is; %FALSE in a search box, where only
 *   "lql:" and the pipe shorthand are LQL
 * @out_query: (out) (optional) (transfer full): the LQL to run
 * @out_text_start: (out) (optional): where the part of @text that is copied
 *   into the query begins
 * @out_query_start: (out) (optional): where that part begins in the query
 *
 * Recognises LQL in @text and says how the query lines up with it: from
 * the two starts on, query and text are the same bytes (up to the text's
 * trailing white space). Editors use this to map positions: a completion
 * in the search box "gtk docs | filter si" is computed in the query
 * `search "gtk docs" | filter si` and placed back in the text.
 *
 *   "lql: QUERY" starting with a source   the query is QUERY
 *   "TEXT | COMMAND ..."                  `search "TEXT" | COMMAND ...`; the
 *                                         part from "|" on lines up
 *   "lql: plain words"                    `search "plain words"`; nothing
 *                                         lines up (both starts at the ends)
 *
 * Returns: %TRUE if @text is LQL (always %TRUE when @expected)
 */
gboolean
lrs_lql_split(
	LqlEnvironment  *environment,
	const gchar     *text,
	gboolean         expected,
	gchar          **out_query,
	guint           *out_text_start,
	guint           *out_query_start
){
	const gchar *body;
	const gchar *end;
	const gchar *pipe;
	gboolean prefixed;
	g_autofree gchar *query = NULL;
	guint text_start = 0;
	guint query_start = 0;

	g_return_val_if_fail(LQL_IS_ENVIRONMENT(environment), FALSE);
	if (out_query != NULL)
		*out_query = NULL;
	if (text == NULL)
		return FALSE;

	/* the body: after leading blanks and "lql:", before trailing blanks */
	body = text;
	while (g_ascii_isspace(*body))
		body++;
	prefixed = g_ascii_strncasecmp(body, LRS_LQL_PREFIX, strlen(LRS_LQL_PREFIX)) == 0;
	if (prefixed) {
		body += strlen(LRS_LQL_PREFIX);
		while (g_ascii_isspace(*body))
			body++;
	}
	end = body + strlen(body);
	while (end > body && g_ascii_isspace(end[-1]))
		end--;

	/* a query starting with a source runs as written */
	if (prefixed || expected) {
		const gchar *after = NULL;
		g_autofree gchar *first = word_at(body, &after);

		if (is_source_word(environment, first) && (*after == '\0' || !g_ascii_isalnum(*after))) {
			if (prefixed) {
				query = g_strndup(body, (gsize)(end - body));
				text_start = (guint)(body - text);
			} else {
				query = g_strdup(text);
			}
			goto done;
		}
	}

	/* TEXT | COMMAND ... */
	pipe = find_shorthand_pipe(environment, body, end);
	if (pipe != NULL) {
		g_autofree gchar *left = g_strstrip(g_strndup(body, (gsize)(pipe - body)));
		g_autofree gchar *quoted = lrs_lql_quote(left);
		g_autofree gchar *rest = g_strndup(pipe, (gsize)(end - pipe));

		query = g_strdup_printf("%s %s %s", LRS_LQL_SEARCH_COMMAND, quoted, rest);
		text_start = (guint)(pipe - text);
		query_start = (guint)(strlen(LRS_LQL_SEARCH_COMMAND) + 1 + strlen(quoted) + 1);
		goto done;
	}

	/* lql: plain words */
	if (prefixed) {
		g_autofree gchar *words = g_strndup(body, (gsize)(end - body));
		g_autofree gchar *quoted = lrs_lql_quote(words);

		query = g_strdup_printf("%s %s", LRS_LQL_SEARCH_COMMAND, quoted);
		text_start = (guint)strlen(text);
		query_start = (guint)strlen(query);
		goto done;
	}
	if (!expected)
		return FALSE;
	query = g_strdup(text);

done:
	if (out_text_start != NULL)
		*out_text_start = text_start;
	if (out_query_start != NULL)
		*out_query_start = query_start;
	if (out_query != NULL)
		*out_query = g_steal_pointer(&query);
	return TRUE;
}

/**
 * lrs_lql_detect:
 * @environment: the environment whose commands are recognised
 * @text: what was typed in a search box
 * @out_query: (out) (optional) (transfer full): the LQL to run
 *
 * Recognises LQL typed where a plain search is expected:
 *
 *   - "lql: QUERY": the rest is LQL; when it does not start with a source,
 *     the shorthand below applies to it, and plain text is a search;
 *   - the pipe shorthand "TEXT | COMMAND ...", where COMMAND is a known,
 *     non-source command: it becomes `search "TEXT" | COMMAND ...`.
 *
 * Text with a "|" not followed by a command ("a | b") stays a plain search.
 * See lrs_lql_split() for how the query lines up with @text.
 *
 * Returns: %TRUE if @text is LQL
 */
gboolean
lrs_lql_detect(
	LqlEnvironment  *environment,
	const gchar     *text,
	gchar          **out_query
){
	return lrs_lql_split(environment, text, FALSE, out_query, NULL, NULL);
}

/**
 * lrs_lql_normalize:
 * @environment: the environment whose commands are recognised
 * @text: text given where LQL is expected (`libresearch query`, /query,
 *   /api/v1/query)
 *
 * A query starting with a source (`search`, `fetch`, `data`) is taken as
 * written; otherwise the "lql:" prefix and the pipe shorthand of
 * lrs_lql_detect() apply. Anything else is returned unchanged, so the
 * parser reports what is wrong with it.
 *
 * Returns: (transfer full): the LQL to run
 */
gchar *
lrs_lql_normalize(
	LqlEnvironment  *environment,
	const gchar     *text
){
	gchar *query = NULL;

	g_return_val_if_fail(LQL_IS_ENVIRONMENT(environment), NULL);
	if (text == NULL)
		return g_strdup("");
	(void)lrs_lql_split(environment, text, TRUE, &query, NULL, NULL);
	return query;
}

/* ------------------------------------------------------------------------ */
/* Running                                                                  */
/* ------------------------------------------------------------------------ */

typedef struct
{
	LqlExecutor  *executor;
	gint64        started;
	gchar        *explain;
} RunData;

static void
run_data_free(
	gpointer  data
){
	RunData *run = data;

	g_clear_object(&run->executor);
	g_free(run->explain);
	g_free(run);
}

static LqlQuery *
prepare(
	LrsContext   *context,
	const gchar  *text,
	GError      **error
){
	if (!lrs_config_get_bool(lrs_context_get_config(context), "lql.enabled")) {
		g_set_error_literal(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT, "LQL is disabled (lql.enabled is false)");
		return NULL;
	}
	return lql_environment_prepare(lrs_context_get_lql_environment(context), text, NULL, error);
}

static void
on_executed(
	GObject       *object,
	GAsyncResult  *result,
	gpointer       user_data
){
	g_autoptr(GTask) task = user_data;
	RunData *data = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	g_autoptr(LqlTable) table = NULL;
	g_autoptr(LrsLqlResult) out = NULL;
	RunState *run;
	guint i;

	table = lql_executor_execute_finish(LQL_EXECUTOR(object), result, &error);
	if (table == NULL) {
		g_task_return_error(task, g_steal_pointer(&error));
		return;
	}
	out = lrs_lql_result_new();
	out->table = g_steal_pointer(&table);
	out->explain = g_steal_pointer(&data->explain);
	out->elapsed_ms = (g_get_monotonic_time() - data->started) / 1000;
	run = g_object_get_data(G_OBJECT(data->executor), RUN_DATA_KEY);
	if (run != NULL) {
		for (i = 0; i < run->responses->len; i++)
			g_ptr_array_add(out->responses, lrs_search_response_ref(g_ptr_array_index(run->responses, i)));
		out->confidential = run->confidential;
		for (i = 0; i < run->warnings->len; i++)
			g_ptr_array_add(out->warnings, g_strdup(g_ptr_array_index(run->warnings, i)));
	}
	g_task_return_pointer(task, g_steal_pointer(&out), (GDestroyNotify)lrs_lql_result_unref);
}

/**
 * lrs_lql_run_async:
 * @context: a context
 * @text: the LQL query
 * @base: (nullable): defaults for every search the query runs (language,
 *   safesearch, disabled engines, no_cache); its text is replaced
 * @lens: (nullable): the lens searches use; %NULL for the context's
 * @explain: whether to explain the plan instead of running it
 * @cancellable: (nullable): a #GCancellable
 * @callback: called when the query finishes
 * @user_data: data for @callback
 *
 * Prepares (parses, checks and plans) and runs an LQL query in @context's
 * environment. With @explain the query is planned only: the result's table
 * is empty and its explain text tells, per engine, what each search sends.
 */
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
){
	g_autoptr(GTask) task = g_task_new(context, cancellable, callback, user_data);
	g_autoptr(GError) error = NULL;
	g_autoptr(LqlQuery) query = NULL;
	RunData *data = g_new0(RunData, 1);
	RunState *run;

	g_return_if_fail(LRS_IS_CONTEXT(context));
	g_return_if_fail(text != NULL);
	g_task_set_source_tag(task, lrs_lql_run_async);
	g_task_set_task_data(task, data, run_data_free);
	data->started = g_get_monotonic_time();

	/* run state first: explaining a search consults the base query too */
	data->executor = lql_executor_new();
	run = run_state_get(data->executor);
	run->base = base != NULL ? lrs_query_ref(base) : NULL;
	run->lens = lens != NULL ? g_object_ref(lens) : NULL;

	query = prepare(context, text, &error);
	if (query == NULL) {
		g_task_return_error(task, g_steal_pointer(&error));
		return;
	}
	if (explain) {
		LrsLqlResult *out = lrs_lql_result_new();

		/* nothing executes, so the source finds the run (the base query)
		 * through the explaining thread rather than an executor */
		g_private_set(&explaining, run);
		out->explain = lql_query_explain(query);
		g_private_set(&explaining, NULL);
		out->table = lql_table_new();
		out->elapsed_ms = (g_get_monotonic_time() - data->started) / 1000;
		g_task_return_pointer(task, out, (GDestroyNotify)lrs_lql_result_unref);
		return;
	}
	lql_executor_execute_async(data->executor, query, cancellable, on_executed, g_steal_pointer(&task));
}

/**
 * lrs_lql_run_finish:
 * @context: a context
 * @result: the #GAsyncResult
 * @error: return location for a #GError (LQL_ERROR, with a position when
 *   the query text is at fault: see lql_error_format())
 *
 * Returns: (transfer full): the result, or %NULL on error
 */
LrsLqlResult *
lrs_lql_run_finish(
	LrsContext    *context,
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, context), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
on_sync_done(
	GObject       *object,
	GAsyncResult  *result,
	gpointer       user_data
){
	GAsyncResult **out = user_data;

	(void)object;
	*out = g_object_ref(result);
}

/**
 * lrs_lql_run_sync:
 * @context: a context
 * @text: the LQL query
 * @base: (nullable): defaults for every search
 * @lens: (nullable): the lens searches use
 * @explain: whether to explain instead of running
 * @cancellable: (nullable): a #GCancellable
 * @error: return location for a #GError
 *
 * lrs_lql_run_async() on a private main context, for the CLI and tests.
 *
 * Returns: (transfer full): the result, or %NULL on error
 */
LrsLqlResult *
lrs_lql_run_sync(
	LrsContext    *context,
	const gchar   *text,
	LrsQuery      *base,
	LrsLens       *lens,
	gboolean       explain,
	GCancellable  *cancellable,
	GError       **error
){
	g_autoptr(GMainContext) main_context = g_main_context_new();
	g_autoptr(GAsyncResult) result = NULL;

	g_main_context_push_thread_default(main_context);
	lrs_lql_run_async(context, text, base, lens, explain, cancellable, on_sync_done, &result);
	while (result == NULL)
		g_main_context_iteration(main_context, TRUE);
	/* fire-and-forget work queued on this context (HTTP stream closes)
	 * must finish here, or it and the context are stranded */
	while (g_main_context_iteration(main_context, FALSE))
		;
	g_main_context_pop_thread_default(main_context);
	return lrs_lql_run_finish(context, result, error);
}

/**
 * lrs_lql_explain:
 * @context: a context
 * @text: the LQL query
 * @base: (nullable): defaults for every search
 * @error: return location for a #GError
 *
 * Plans @text without running it.
 *
 * Returns: (transfer full): the plan, or %NULL on error
 */
gchar *
lrs_lql_explain(
	LrsContext   *context,
	const gchar  *text,
	LrsQuery     *base,
	GError      **error
){
	g_autoptr(LrsLqlResult) result = lrs_lql_run_sync(context, text, base, NULL, TRUE, NULL, error);

	return result != NULL ? g_strdup(result->explain) : NULL;
}
