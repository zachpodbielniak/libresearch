/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-search-service.c - the one search operation every surface calls */

#include "lrs-error.h"
#include "core/lrs-search-service.h"
#include "core/lrs-ranker.h"
#include "engine/lrs-declarative-engine.h"
#include "model/lrs-constraint.h"
#include "interfaces/lrs-interfaces.h"

#include <string.h>

/*
 * The pipeline for one search:
 *
 *   1. validate the query (shared bounds, lrs_query_validate)
 *   2. query rewriters from modules, in priority order (transform)
 *   3. bangs: a redirecting bang ends the search with response->redirect;
 *      a selecting bang changes the category and/or engine list; a lone
 *      "!" asks for the first result ("lucky"); then operators typed in
 *      the text (site:, filetype:, intitle:, after:, ...) become
 *      constraints (lrs_query_extract_operators)
 *   4. engine selection: category, enabled state (an explicit engine list
 *      may name disabled engines), user exclusions, paging support, and
 *      health (suspended engines are reported, not queried)
 *   5. every selected engine runs concurrently with its own deadline; a
 *      cached response is used when fresh
 *   6. infobox providers run concurrently with the engines (page 1 only)
 *   7. merge with weighted reciprocal-rank fusion, apply the lens, run
 *      module result filters, sort, cut to the page size (results a
 *      filter hid are kept apart in response->hidden)
 *
 * Partial failure is normal: the response carries a status per engine.
 * Only invalid input, an empty engine selection or cancellation complete
 * the task with an error.
 */

struct _LrsSearchService
{
	GObject      parent_instance;
	LrsContext  *context;
};

G_DEFINE_FINAL_TYPE(LrsSearchService, lrs_search_service, G_TYPE_OBJECT)

static void
lrs_search_service_dispose(GObject *object)
{
	g_clear_object(&LRS_SEARCH_SERVICE(object)->context);
	G_OBJECT_CLASS(lrs_search_service_parent_class)->dispose(object);
}

static void
lrs_search_service_class_init(LrsSearchServiceClass *klass)
{
	G_OBJECT_CLASS(klass)->dispose = lrs_search_service_dispose;
}

static void
lrs_search_service_init(LrsSearchService *self)
{
	(void)self;
}

/**
 * lrs_search_service_new:
 * @context: the context supplying engines and services
 *
 * Returns: (transfer full): a new service
 */
LrsSearchService *
lrs_search_service_new(
	LrsContext  *context
){
	LrsSearchService *self;

	g_return_val_if_fail(LRS_IS_CONTEXT(context), NULL);
	self = g_object_new(LRS_TYPE_SEARCH_SERVICE, NULL);
	self->context = g_object_ref(context);
	return self;
}

/**
 * lrs_search_service_get_context:
 * @self: a #LrsSearchService
 *
 * Returns: (transfer none): the context
 */
LrsContext *
lrs_search_service_get_context(
	LrsSearchService  *self
){
	g_return_val_if_fail(LRS_IS_SEARCH_SERVICE(self), NULL);
	return self->context;
}

/**
 * lrs_search_service_select_engines:
 * @self: a #LrsSearchService
 * @query: the (bang-processed) query
 * @out_skipped: (nullable) (element-type LrsEngineStatus): receives a
 *   SUSPENDED status for each engine skipped because of its health
 *
 * Returns: (transfer container) (element-type LrsEngine): engines to query,
 *   sorted by id
 */
GPtrArray *
lrs_search_service_select_engines(
	LrsSearchService  *self,
	LrsQuery          *query,
	GPtrArray         *out_skipped
){
	g_autoptr(GPtrArray) all = NULL;
	GPtrArray *selected;
	guint i;

	g_return_val_if_fail(LRS_IS_SEARCH_SERVICE(self), NULL);

	all = lrs_context_list_engines(self->context);
	selected = g_ptr_array_new_with_free_func(g_object_unref);
	for (i = 0; i < all->len; i++) {
		LrsEngine *engine = g_ptr_array_index(all, i);
		const gchar *id = lrs_engine_get_id(engine);
		const gchar *family = lrs_engine_get_family(engine);
		/* an explicit list names the engine or its whole family */
		gboolean explicit_pick = query->engines != NULL &&
			(g_strv_contains((const gchar * const *)query->engines, id) ||
			 g_strv_contains((const gchar * const *)query->engines, family));
		gint64 remaining;

		if (!lrs_engine_supports_category(engine, query->category))
			continue;
		if (lrs_engine_get_disabled_reason(engine) != NULL)
			continue;
		if (!lrs_engine_get_enabled(engine) && !explicit_pick)
			continue;
		if (query->engines != NULL ? !explicit_pick
		    : !lrs_query_wants_engine(query, id) || !lrs_query_wants_engine(query, family))
			continue;
		if (query->page > 1 && !lrs_engine_get_paging(engine))
			continue;
		if (lrs_engine_health_is_suspended(lrs_context_get_health(self->context), id, &remaining)) {
			if (out_skipped != NULL) {
				LrsEngineStatus *status = lrs_engine_status_new(id, LRS_ENGINE_STATE_SUSPENDED);

				status->engine_name = g_strdup(lrs_engine_get_name(engine));
				status->message = g_strdup_printf("suspended for another %" G_GINT64_FORMAT " s",
				                                  remaining);
				g_ptr_array_add(out_skipped, status);
			}
			continue;
		}
		g_ptr_array_add(selected, g_object_ref(engine));
	}
	return selected;
}

/* ------------------------------------------------------------------------ */
/* One search                                                               */
/* ------------------------------------------------------------------------ */

typedef struct _SearchOp SearchOp;

typedef struct
{
	SearchOp     *op;
	LrsEngine    *engine;
	SoupMessage  *message;
	gchar        *cache_key;
	gchar        *base_uri;
	gint64        started;
	guint         index;
	GCancellable *cancellable;    /* this engine's: cut off as a straggler */
	GCancellable *parent;         /* the search's, may be NULL */
	gulong        parent_handler;
	gboolean      done;
	gboolean      cut_off;
} EngineJob;

struct _SearchOp
{
	LrsSearchService   *service;
	LrsContext         *context;
	LrsSearchResponse  *response;
	LrsLens            *lens;
	GTask              *task;
	GPtrArray          *jobs;           /* EngineJob* */
	GPtrArray          *engine_lists;   /* GPtrArray<LrsResult> per job, NULL until done */
	GPtrArray          *job_status;     /* LrsEngineStatus per job */
	GPtrArray          *infoboxes;      /* LrsInfobox or NULL per provider slot */
	guint               pending;
	gint64              started;
	gboolean            lucky;
	gboolean            finished;
	GPtrArray          *merged;         /* LrsResult, while the filters run */
	GPtrArray          *filters;        /* LrsResultFilter (owned refs) */
	guint               next_filter;
	guint               straggler_ms;   /* search.straggler_ms */
	GSource            *straggler;      /* cuts off slow engines, once armed */
};

static void
engine_job_free(
	gpointer  data
){
	EngineJob *job = data;

	if (job->parent != NULL && job->parent_handler != 0)
		g_cancellable_disconnect(job->parent, job->parent_handler);
	g_clear_object(&job->parent);
	g_clear_object(&job->cancellable);
	g_clear_object(&job->engine);
	g_clear_object(&job->message);
	g_free(job->cache_key);
	g_free(job->base_uri);
	g_free(job);
}

static void
search_op_free(
	gpointer  data
){
	SearchOp *op = data;

	if (op->straggler != NULL) {
		g_source_destroy(op->straggler);
		g_source_unref(op->straggler);
	}
	g_clear_object(&op->service);
	g_clear_object(&op->context);
	g_clear_object(&op->lens);
	if (op->response != NULL)
		lrs_search_response_unref(op->response);
	g_ptr_array_unref(op->jobs);
	g_ptr_array_unref(op->engine_lists);
	g_ptr_array_unref(op->job_status);
	g_ptr_array_unref(op->infoboxes);
	if (op->merged != NULL)
		g_ptr_array_unref(op->merged);
	if (op->filters != NULL)
		g_ptr_array_unref(op->filters);
	g_free(op);
}

static void
null_safe_ptr_array_unref(
	gpointer  data
){
	if (data != NULL)
		g_ptr_array_unref(data);
}

static void
null_safe_infobox_unref(
	gpointer  data
){
	if (data != NULL)
		lrs_infobox_unref(data);
}

static void run_next_filter(SearchOp *op);

/* Last stage: sort, page, attach infoboxes, answer the task. */
static void
finish_search(
	SearchOp  *op
){
	LrsConfig *config = lrs_context_get_config(op->context);
	LrsSearchResponse *response = op->response;
	LrsQuery *query = response->query;
	GPtrArray *merged = op->merged;
	guint limit;
	guint i;

	if (g_task_return_error_if_cancelled(op->task)) {
		g_object_unref(op->task);
		return;
	}
	lrs_ranker_sort(merged);

	/* results a filter hid go to their own list, so every surface can
	 * say what was hidden and why; they do not use up the page size */
	limit = query->limit > 0 ? query->limit :
		(guint)lrs_config_get_int(config, "search.results_per_page");
	for (i = 0; i < merged->len; i++) {
		LrsResult *r = g_ptr_array_index(merged, i);

		if (r->hidden_by != NULL)
			g_ptr_array_add(response->hidden, lrs_result_ref(r));
		else if (response->results->len < limit)
			g_ptr_array_add(response->results, lrs_result_ref(r));
	}

	for (i = 0; i < op->infoboxes->len; i++) {
		LrsInfobox *box = g_ptr_array_index(op->infoboxes, i);

		if (box != NULL)
			g_ptr_array_add(response->infoboxes, lrs_infobox_ref(box));
	}

	if (op->lucky && response->results->len > 0)
		response->redirect = g_strdup(((LrsResult *)g_ptr_array_index(response->results, 0))->url);

	response->elapsed_ms = (g_get_monotonic_time() - op->started) / 1000;
	g_task_return_pointer(op->task, lrs_search_response_ref(response),
	                      (GDestroyNotify)lrs_search_response_unref);
	g_object_unref(op->task);
}

static void
on_filter_done(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	SearchOp *op = user_data;
	g_autoptr(GError) error = NULL;

	/* a failing filter is logged and the search goes on without it; its
	 * message also becomes a response warning, so every surface says the
	 * results were not filtered (the filter words it for the user) */
	if (!lrs_result_filter_filter_finish(LRS_RESULT_FILTER(source), result, &error) &&
	    !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
		g_message("result filter %s: %s", G_OBJECT_TYPE_NAME(source), error->message);
		lrs_search_response_add_warning(op->response, error->message);
	}
	run_next_filter(op);
}

/* Filters run one after another in priority order, each awaited. */
static void
run_next_filter(
	SearchOp  *op
){
	LrsResultFilter *filter;

	if (op->next_filter >= op->filters->len) {
		finish_search(op);
		return;
	}
	filter = g_ptr_array_index(op->filters, op->next_filter++);
	lrs_result_filter_filter_async(filter, op->response->query, op->merged,
	                               g_task_get_cancellable(op->task), on_filter_done, op);
}

/* Runs once every engine and infobox job has completed. */
/* ------------------------------------------------------------------------ */
/* Constraints the engines could not apply                                  */
/* ------------------------------------------------------------------------ */

/*
 * A query's constraints (site, filetype, dates, ...) go to every engine
 * in that engine's own syntax where it has one, and every result is
 * checked again on its own fields: engines treat operators loosely (a
 * site: search may still return other hosts), so whatever the result can
 * decide (its URL, title, a known date or extra) is final. An engine that
 * applied a constraint natively vouches for its results only where the
 * result cannot decide: a word or phrase missing from a short snippet, a
 * missing date or extra. A date constraint on a result without a date
 * also passes if an engine narrowed the search by its time-range
 * parameter. Alternatives (constraints sharing a group) pass when any of
 * them does; an engine vouches for a group only if it applied every
 * member.
 */

static gboolean
engine_vouches(
	SearchOp             *op,
	LrsResult            *result,
	LrsQuery             *query,
	const LrsConstraint  *constraint
){
	guint group = lrs_constraint_get_group(constraint);
	guint e;

	for (e = 0; result->engines != NULL && e < result->engines->len; e++) {
		LrsEngine *engine = lrs_context_get_engine(op->context, g_ptr_array_index(result->engines, e));
		gboolean all = TRUE;
		guint i;

		if (engine == NULL)
			continue;
		if (group == 0) {
			if (lrs_engine_applies_constraint(engine, constraint))
				return TRUE;
			continue;
		}
		for (i = 0; i < query->constraints->len && all; i++) {
			const LrsConstraint *member = g_ptr_array_index(query->constraints, i);

			if (lrs_constraint_get_group(member) == group)
				all = lrs_engine_applies_constraint(engine, member);
		}
		if (all)
			return TRUE;
	}
	return FALSE;
}

static gboolean
time_approximated(
	SearchOp   *op,
	LrsResult  *result,
	LrsQuery   *query
){
	guint e;

	for (e = 0; result->engines != NULL && e < result->engines->len; e++) {
		LrsEngine *engine = lrs_context_get_engine(op->context, g_ptr_array_index(result->engines, e));

		if (engine != NULL && LRS_IS_DECLARATIVE_ENGINE(engine) &&
		    lrs_declarative_engine_approximates_time(LRS_DECLARATIVE_ENGINE(engine), query))
			return TRUE;
	}
	return FALSE;
}

static gboolean
constraint_passes(
	SearchOp             *op,
	LrsResult            *result,
	LrsQuery             *query,
	const LrsConstraint  *constraint
){
	LrsConstraintKind kind = lrs_constraint_get_kind(constraint);
	gboolean known = TRUE;
	gboolean match;
	gboolean inconclusive;

	match = lrs_constraint_matches(constraint, result, &known);
	/* a snippet is part of the page: not finding a word in it proves nothing */
	inconclusive = !match && !lrs_constraint_get_negated(constraint) &&
	               (kind == LRS_CONSTRAINT_INTEXT || kind == LRS_CONSTRAINT_PHRASE);
	if (known && !inconclusive)
		return match;
	if (engine_vouches(op, result, query, constraint))
		return TRUE;
	if (!known && (kind == LRS_CONSTRAINT_AFTER || kind == LRS_CONSTRAINT_BEFORE) && !lrs_constraint_get_negated(constraint))
		return time_approximated(op, result, query);
	return FALSE;
}

static gboolean
result_satisfies(
	SearchOp   *op,
	LrsResult  *result,
	LrsQuery   *query
){
	g_autoptr(GHashTable) groups = g_hash_table_new(g_direct_hash, g_direct_equal);
	GHashTableIter iter;
	gpointer passed;
	guint i;

	for (i = 0; i < query->constraints->len; i++) {
		const LrsConstraint *c = g_ptr_array_index(query->constraints, i);
		guint group = lrs_constraint_get_group(c);
		gboolean ok;

		if (group == 0) {
			if (!constraint_passes(op, result, query, c))
				return FALSE;
			continue;
		}
		/* a group passes when any member does */
		if (GPOINTER_TO_INT(g_hash_table_lookup(groups, GUINT_TO_POINTER(group))) == 2)
			continue;
		ok = constraint_passes(op, result, query, c);
		g_hash_table_replace(groups, GUINT_TO_POINTER(group), GINT_TO_POINTER(ok ? 2 : 1));
	}
	g_hash_table_iter_init(&iter, groups);
	while (g_hash_table_iter_next(&iter, NULL, &passed)) {
		if (GPOINTER_TO_INT(passed) != 2)
			return FALSE;
	}
	return TRUE;
}

static void
apply_constraints(
	SearchOp  *op
){
	LrsQuery *query = op->response->query;
	guint i;

	if (query->constraints == NULL || query->constraints->len == 0)
		return;
	for (i = op->merged->len; i > 0; i--) {
		if (!result_satisfies(op, g_ptr_array_index(op->merged, i - 1), query))
			g_ptr_array_remove_index(op->merged, i - 1);
	}
}

static void
complete(
	SearchOp  *op
){
	LrsConfig *config = lrs_context_get_config(op->context);
	LrsSearchResponse *response = op->response;
	g_autoptr(GHashTable) weights = NULL;
	g_autoptr(GPtrArray) lists = NULL;
	guint i;

	if (op->finished)
		return;
	op->finished = TRUE;
	if (op->straggler != NULL) {
		g_source_destroy(op->straggler);
		g_clear_pointer(&op->straggler, g_source_unref);
	}

	if (g_task_return_error_if_cancelled(op->task)) {
		g_object_unref(op->task);
		return;
	}

	/* statuses in job order (sorted by engine id), after any SUSPENDED ones */
	for (i = 0; i < op->job_status->len; i++)
		g_ptr_array_add(response->statuses,
		                lrs_engine_status_ref(g_ptr_array_index(op->job_status, i)));

	/* merge */
	weights = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, g_free);
	lists = g_ptr_array_new();
	for (i = 0; i < op->jobs->len; i++) {
		EngineJob *job = g_ptr_array_index(op->jobs, i);
		gdouble *w = g_new(gdouble, 1);

		*w = lrs_engine_get_weight(job->engine);
		g_hash_table_replace(weights, (gpointer)lrs_engine_get_id(job->engine), w);
		if (g_ptr_array_index(op->engine_lists, i) != NULL)
			g_ptr_array_add(lists, g_ptr_array_index(op->engine_lists, i));
	}
	op->merged = lrs_ranker_merge(lists, weights, (guint)lrs_config_get_int(config, "search.rrf_k"));

	if (op->lens != NULL)
		lrs_lens_apply(op->lens, op->merged);
	apply_constraints(op);

	/* module filters, possibly asynchronous (a filter that asks a
	 * service); the implementor list holds references for the run */
	op->filters = lrs_module_manager_get_implementors(lrs_context_get_modules(op->context),
	                                                  LRS_TYPE_RESULT_FILTER);
	op->next_filter = 0;
	run_next_filter(op);
}

static void
job_done(
	SearchOp  *op
){
	g_assert(op->pending > 0);
	if (--op->pending == 0)
		complete(op);
}

/*
 * Stragglers: once one engine has answered with results, the engines
 * still running get search.straggler_ms more, not their whole timeout.
 * One slow engine (Openverse often takes 4-50 s) then no longer holds
 * every search of its category to the timeout. A cut-off engine is
 * reported as a timeout, with the reason.
 */
static gboolean
on_stragglers(
	gpointer  user_data
){
	SearchOp *op = user_data;
	guint i;

	g_clear_pointer(&op->straggler, g_source_unref);
	for (i = 0; i < op->jobs->len; i++) {
		EngineJob *job = g_ptr_array_index(op->jobs, i);

		if (!job->done && job->cancellable != NULL) {
			job->cut_off = TRUE;
			g_cancellable_cancel(job->cancellable);
		}
	}
	return G_SOURCE_REMOVE;
}

/* The search's cancellation reaches each engine's own cancellable. */
static void
forward_cancel(
	GCancellable  *parent,
	gpointer       user_data
){
	(void)parent;
	g_cancellable_cancel(G_CANCELLABLE(user_data));
}

/* Called when an engine answered with results: arms the cut-off once. */
static void
arm_stragglers(
	SearchOp  *op
){
	gboolean waiting = FALSE;
	guint i;

	if (op->straggler != NULL || op->straggler_ms == 0 || op->finished)
		return;
	for (i = 0; i < op->jobs->len; i++)
		waiting |= !((EngineJob *)g_ptr_array_index(op->jobs, i))->done;
	if (!waiting)
		return;
	op->straggler = g_timeout_source_new(op->straggler_ms);
	g_source_set_callback(op->straggler, on_stragglers, op, NULL);
	g_source_attach(op->straggler, g_main_context_get_thread_default());
}

/* Records the outcome of one engine, parsing @body when there is one. */
static void
finish_job(
	EngineJob   *job,
	guint        http_status,
	GBytes      *body,
	gboolean     cached,
	GError      *transport_error
){
	SearchOp *op = job->op;
	LrsQuery *query = op->response->query;
	LrsEngineStatus *status;
	g_autoptr(GPtrArray) results = NULL;
	g_autoptr(GError) parse_error = NULL;
	LrsEngineState state;
	LrsConfig *config = lrs_context_get_config(op->context);

	status = g_ptr_array_index(op->job_status, job->index);
	status->http_status = http_status;
	status->cached = cached;
	status->elapsed_ms = (g_get_monotonic_time() - job->started) / 1000;
	job->done = TRUE;

	if (transport_error != NULL && job->cut_off &&
	    g_error_matches(transport_error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
		state = LRS_ENGINE_STATE_TIMEOUT;
		status->message = g_strdup_printf("cut off %u ms after the first engine answered (search.straggler_ms)",
		                                  op->straggler_ms);
	} else if (transport_error != NULL) {
		if (g_error_matches(transport_error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			state = LRS_ENGINE_STATE_CANCELLED;
		else if (g_error_matches(transport_error, LRS_ERROR, LRS_ERROR_TIMEOUT))
			state = LRS_ENGINE_STATE_TIMEOUT;
		else
			state = LRS_ENGINE_STATE_FETCH_ERROR;
		status->message = g_strdup(transport_error->message);
	} else {
		if (http_status >= 200 && http_status < 300)
			results = lrs_engine_parse(job->engine, query, job->base_uri, body, &parse_error);
		state = lrs_engine_classify(job->engine, http_status, body,
		                            results != NULL ? results->len : 0);
		if (parse_error != NULL && state == LRS_ENGINE_STATE_EMPTY) {
			state = LRS_ENGINE_STATE_PARSE_MISMATCH;
			status->message = g_strdup(parse_error->message);
		} else if (state == LRS_ENGINE_STATE_FETCH_ERROR || state == LRS_ENGINE_STATE_BLOCKED) {
			status->message = g_strdup_printf("HTTP %u", http_status);
		}
		/* only healthy answers are worth caching */
		if (!cached && op->context != NULL && lrs_context_get_cache(op->context) != NULL &&
		    (state == LRS_ENGINE_STATE_OK || state == LRS_ENGINE_STATE_EMPTY) && body != NULL) {
			g_autofree gchar *code = g_strdup_printf("%u", http_status);

			lrs_cache_store(lrs_context_get_cache(op->context), "engine", job->cache_key, body,
			                code, NULL);
		}
	}

	status->state = state;
	if (state == LRS_ENGINE_STATE_OK && results != NULL) {
		status->n_results = results->len;
		g_ptr_array_index(op->engine_lists, job->index) = g_steal_pointer(&results);
		arm_stragglers(op);
	}
	/* a cut-off straggler did not fail, it was only slower than the
	 * others: it never counts toward suspension */
	if (!cached && !job->cut_off)
		lrs_engine_health_record(lrs_context_get_health(op->context), lrs_engine_get_id(job->engine),
		                         state, status->elapsed_ms, status->message);
	/* an answer that ignored the requested time range says so, since
	 * nothing downstream can tell its results apart */
	if ((state == LRS_ENGINE_STATE_OK || state == LRS_ENGINE_STATE_EMPTY) && status->message == NULL &&
	    query->time_range != LRS_TIME_RANGE_ANY && LRS_IS_DECLARATIVE_ENGINE(job->engine) &&
	    !lrs_declarative_engine_supports_time_range(LRS_DECLARATIVE_ENGINE(job->engine), query->time_range))
		status->message = g_strdup_printf("time range '%s' not applied: the engine has no date filter",
		                                  lrs_time_range_to_string(query->time_range));
	if (lrs_config_get_bool(config, "privacy.log_queries"))
		g_message("engine %s: %s (%u results, %" G_GINT64_FORMAT " ms) for '%s'",
		          lrs_engine_get_id(job->engine), lrs_engine_state_to_string(state),
		          status->n_results, status->elapsed_ms, query->text);
	else
		g_debug("engine %s: %s (%u results, %" G_GINT64_FORMAT " ms)",
		        lrs_engine_get_id(job->engine), lrs_engine_state_to_string(state),
		        status->n_results, status->elapsed_ms);
	job_done(op);
}

static void
on_engine_response(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	EngineJob *job = user_data;
	g_autoptr(GBytes) body = NULL;
	g_autoptr(GError) error = NULL;

	body = lrs_http_client_send_finish(LRS_HTTP_CLIENT(source), result, &error);
	if (body == NULL) {
		finish_job(job, 0, NULL, FALSE, error);
		return;
	}
	g_free(job->base_uri);
	job->base_uri = g_uri_to_string(soup_message_get_uri(job->message));
	finish_job(job, soup_message_get_status(job->message), body, FALSE, NULL);
}

/* Cache hits complete from an idle so every job finishes asynchronously
 * and in a uniform order relative to the caller. */
typedef struct
{
	EngineJob  *job;
	GBytes     *body;
	guint       status;
} CachedHit;

static gboolean
deliver_cached(
	gpointer  user_data
){
	CachedHit *hit = user_data;

	finish_job(hit->job, hit->status, hit->body, TRUE, NULL);
	g_bytes_unref(hit->body);
	g_free(hit);
	return G_SOURCE_REMOVE;
}

static gchar *
cache_key_for(
	SoupMessage  *message
){
	g_autofree gchar *uri = g_uri_to_string(soup_message_get_uri(message));

	/* POST bodies are part of the request identity */
	return g_strdup_printf("%s %s", soup_message_get_method(message), uri);
}

/*
 * A local engine (lrs_engine_is_local(): the personal index) answers
 * without HTTP. It runs from an idle callback on the search's context so
 * every engine completes asynchronously, and is never cached: its data
 * is already local.
 */
static gboolean
run_local_engine(
	gpointer  user_data
){
	EngineJob *job = user_data;
	SearchOp *op = job->op;
	LrsEngineStatus *status = g_ptr_array_index(op->job_status, job->index);
	g_autoptr(GPtrArray) results = NULL;
	g_autoptr(GError) error = NULL;

	results = lrs_engine_search_local(job->engine, op->response->query, &error);
	status->elapsed_ms = (g_get_monotonic_time() - job->started) / 1000;
	job->done = TRUE;
	if (results == NULL) {
		status->state = LRS_ENGINE_STATE_FETCH_ERROR;
		status->message = g_strdup(error != NULL ? error->message : "local engine failed");
	} else if (results->len == 0) {
		status->state = LRS_ENGINE_STATE_EMPTY;
	} else {
		status->state = LRS_ENGINE_STATE_OK;
		status->n_results = results->len;
		g_ptr_array_index(op->engine_lists, job->index) = g_steal_pointer(&results);
		arm_stragglers(op);
	}
	lrs_engine_health_record(lrs_context_get_health(op->context), lrs_engine_get_id(job->engine),
	                         status->state, status->elapsed_ms, status->message);
	g_debug("engine %s: %s (%u results, local)", lrs_engine_get_id(job->engine),
	        lrs_engine_state_to_string(status->state), status->n_results);
	job_done(op);
	return G_SOURCE_REMOVE;
}

static void
start_engine(
	SearchOp   *op,
	EngineJob  *job,
	GCancellable  *cancellable
){
	LrsConfig *config = lrs_context_get_config(op->context);
	LrsQuery *query = op->response->query;
	LrsCache *cache = lrs_context_get_cache(op->context);
	g_autoptr(GError) error = NULL;
	LrsHttpOptions options;
	guint timeout;

	job->started = g_get_monotonic_time();
	if (lrs_engine_is_local(job->engine)) {
		GSource *idle = g_idle_source_new();

		g_source_set_callback(idle, run_local_engine, job, NULL);
		g_source_attach(idle, g_main_context_get_thread_default());
		g_source_unref(idle);
		return;
	}
	job->message = lrs_engine_build_message(job->engine, query, &error);
	if (job->message == NULL) {
		finish_job(job, 0, NULL, FALSE, error);
		return;
	}
	job->cache_key = cache_key_for(job->message);
	job->base_uri = g_uri_to_string(soup_message_get_uri(job->message));

	if (cache != NULL && !query->no_cache) {
		g_autofree gchar *code = NULL;
		GBytes *body = lrs_cache_lookup(cache, "engine", job->cache_key,
		                                lrs_config_get_int(config, "cache.ttl_search"), &code);

		if (body != NULL) {
			CachedHit *hit = g_new0(CachedHit, 1);

			hit->job = job;
			hit->body = body;
			hit->status = code != NULL ? (guint)g_ascii_strtoull(code, NULL, 10) : 200;
			if (hit->status == 0)
				hit->status = 200;
			{
				/* the thread-default context, so search_sync's private loop runs it */
				GSource *idle = g_idle_source_new();

				g_source_set_callback(idle, deliver_cached, hit, NULL);
				g_source_attach(idle, g_main_context_get_thread_default());
				g_source_unref(idle);
			}
			return;
		}
	}

	timeout = lrs_engine_get_timeout_ms(job->engine);
	if (timeout == 0)
		timeout = (guint)lrs_config_get_int(config, "search.timeout_ms");
	lrs_http_client_options_init(&options);
	options.timeout_ms = timeout;
	options.max_bytes = (gsize)lrs_config_get_int(config, "http.max_response_bytes");
	options.max_retries = (guint)lrs_config_get_int(config, "http.max_retries");
	options.language = query->language;
	/* the engine's own cancellable, so a straggler can be cut off alone */
	job->cancellable = g_cancellable_new();
	if (cancellable != NULL) {
		job->parent = g_object_ref(cancellable);
		job->parent_handler = g_cancellable_connect(cancellable, G_CALLBACK(forward_cancel),
		                                            job->cancellable, NULL);
	}
	lrs_http_client_send_async(lrs_context_get_http_client(op->context), job->message, &options,
	                           job->cancellable, on_engine_response, job);
}

typedef struct
{
	SearchOp  *op;
	guint      slot;
	gchar     *provider_id;
} InfoboxJob;

static void
on_infobox(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	InfoboxJob *job = user_data;
	g_autoptr(GError) error = NULL;
	LrsInfobox *box;

	box = lrs_infobox_provider_fetch_finish(LRS_INFOBOX_PROVIDER(source), result, &error);
	if (box != NULL)
		g_ptr_array_index(job->op->infoboxes, job->slot) = box;
	else if (error != NULL && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		g_debug("infobox %s: %s", job->provider_id, error->message);
	job_done(job->op);
	g_free(job->provider_id);
	g_free(job);
}

/**
 * lrs_search_service_search_async:
 * @self: a #LrsSearchService
 * @query: the query; it is copied, so the caller's value is untouched
 * @lens: (nullable): the lens to apply; %NULL uses the context's
 * @cancellable: (nullable): cancels every outstanding engine request
 * @callback: completion callback
 * @user_data: data for @callback
 *
 * Runs one search (see the pipeline at the top of this file).
 */
void
lrs_search_service_search_async(
	LrsSearchService     *self,
	LrsQuery             *query,
	LrsLens              *lens,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	LrsConfig *config;
	g_autoptr(LrsQuery) work = NULL;
	g_autoptr(GPtrArray) rewriters = NULL;
	g_autoptr(GPtrArray) engines = NULL;
	g_autoptr(GPtrArray) skipped = NULL;
	g_autofree gchar *remaining = NULL;
	const LrsBang *bang;
	GError *error = NULL;
	GTask *task;
	SearchOp *op;
	gboolean lucky = FALSE;
	guint i;

	g_return_if_fail(LRS_IS_SEARCH_SERVICE(self));
	g_return_if_fail(query != NULL);

	config = lrs_context_get_config(self->context);
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lrs_search_service_search_async);

	if (!lrs_query_validate(query, &error)) {
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	work = lrs_query_copy(query);
	if (work->language == NULL)
		lrs_query_set_language(work, lrs_config_get_string(config, "search.language"));

	/* 2. rewriters */
	rewriters = lrs_module_manager_get_implementors(lrs_context_get_modules(self->context),
	                                                LRS_TYPE_QUERY_REWRITER);
	for (i = 0; i < rewriters->len; i++) {
		g_autofree gchar *text = lrs_query_rewriter_rewrite(g_ptr_array_index(rewriters, i), work);

		if (text != NULL && g_utf8_validate(text, -1, NULL) && text[0] != '\0')
			lrs_query_set_text(work, text);
	}

	/* 3. bangs */
	bang = lrs_bang_table_extract(lrs_context_get_bangs(self->context), work->text, &remaining, &lucky);
	if (bang != NULL || lucky)
		lrs_query_set_text(work, remaining);
	if (bang != NULL && bang->url != NULL) {
		LrsSearchResponse *response = lrs_search_response_new(work);

		response->redirect = lrs_bang_build_url(bang, work->text);
		g_task_return_pointer(task, response, (GDestroyNotify)lrs_search_response_unref);
		g_object_unref(task);
		return;
	}
	if (bang != NULL) {
		if (bang->category >= 0)
			work->category = (LrsCategory)bang->category;
		if (bang->engines != NULL)
			lrs_query_set_engines(work, (const gchar * const *)bang->engines);
	}

	/* 3b. operators typed in the text (site:, filetype:, ...) become
	 * constraints, so engines translate them and the rest are checked */
	lrs_query_extract_operators(work);
	if (!lrs_query_validate(work, &error)) {
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}

	/* 4. engines */
	skipped = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_engine_status_unref);
	engines = lrs_search_service_select_engines(self, work, skipped);
	if (engines->len == 0 && skipped->len == 0) {
		g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_NO_ENGINES,
		                        "no enabled engine serves the '%s' category%s",
		                        lrs_category_to_string(work->category),
		                        work->engines != NULL ? " with the requested engines" : "");
		g_object_unref(task);
		return;
	}

	/* private data in play: modules that send results elsewhere skip it,
	 * and the query is not sent to the infobox services either */
	for (i = 0; i < engines->len; i++) {
		if (lrs_engine_get_confidential(g_ptr_array_index(engines, i)))
			work->confidential = TRUE;
	}
	if (work->confidential)
		work->infoboxes = FALSE;

	op = g_new0(SearchOp, 1);
	op->service = g_object_ref(self);
	op->context = g_object_ref(self->context);
	op->response = lrs_search_response_new(work);
	op->lens = g_object_ref(lens != NULL ? lens : lrs_context_get_lens(self->context));
	op->task = task;
	op->jobs = g_ptr_array_new_with_free_func(engine_job_free);
	op->engine_lists = g_ptr_array_new_with_free_func(null_safe_ptr_array_unref);
	op->job_status = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_engine_status_unref);
	op->infoboxes = g_ptr_array_new_with_free_func(null_safe_infobox_unref);
	op->started = g_get_monotonic_time();
	op->lucky = lucky;
	op->straggler_ms = (guint)lrs_config_get_int(config, "search.straggler_ms");
	g_task_set_task_data(task, op, search_op_free);
	/* engines report cancellation themselves; complete() maps it */
	g_task_set_check_cancellable(task, FALSE);

	for (i = 0; i < skipped->len; i++)
		g_ptr_array_add(op->response->statuses, lrs_engine_status_ref(g_ptr_array_index(skipped, i)));

	for (i = 0; i < engines->len; i++) {
		EngineJob *job = g_new0(EngineJob, 1);
		LrsEngineStatus *status;

		job->op = op;
		job->engine = g_object_ref(g_ptr_array_index(engines, i));
		job->index = i;
		g_ptr_array_add(op->jobs, job);
		g_ptr_array_add(op->engine_lists, NULL);
		status = lrs_engine_status_new(lrs_engine_get_id(job->engine), LRS_ENGINE_STATE_OK);
		status->engine_name = g_strdup(lrs_engine_get_name(job->engine));
		g_ptr_array_add(op->job_status, status);
	}

	/* the +1 guard keeps complete() from running before every job started */
	op->pending = op->jobs->len + 1;

	/* 6. infoboxes */
	if (work->page == 1 && work->infoboxes && lrs_config_get_bool(config, "search.infoboxes")) {
		GPtrArray *providers = lrs_context_get_infobox_providers(self->context);

		for (i = 0; i < providers->len; i++) {
			LrsInfoboxProvider *provider = g_ptr_array_index(providers, i);
			InfoboxJob *ijob;

			if (!lrs_infobox_provider_matches(provider, op->response->query))
				continue;
			ijob = g_new0(InfoboxJob, 1);
			ijob->op = op;
			ijob->slot = op->infoboxes->len;
			ijob->provider_id = g_strdup(lrs_infobox_provider_get_id(provider));
			g_ptr_array_add(op->infoboxes, NULL);
			op->pending++;
			lrs_infobox_provider_fetch_async(provider, lrs_context_get_http_client(self->context),
			                                 lrs_context_get_cache(self->context), op->response->query,
			                                 cancellable, on_infobox, ijob);
		}
	}

	/* 5. engines */
	for (i = 0; i < op->jobs->len; i++)
		start_engine(op, g_ptr_array_index(op->jobs, i), cancellable);
	job_done(op);
}

/**
 * lrs_search_service_search_finish:
 * @self: a #LrsSearchService
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the response
 */
LrsSearchResponse *
lrs_search_service_search_finish(
	LrsSearchService  *self,
	GAsyncResult      *result,
	GError           **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

typedef struct
{
	GMainLoop     *loop;
	GAsyncResult  *result;
} SyncData;

static void
on_sync_done(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	SyncData *data = user_data;

	(void)source;
	data->result = g_object_ref(result);
	g_main_loop_quit(data->loop);
}

/**
 * lrs_search_service_search_sync:
 * @self: a #LrsSearchService
 * @query: the query
 * @lens: (nullable): the lens
 * @cancellable: (nullable): a #GCancellable
 * @error: return location for a #GError
 *
 * Runs a search on a private main context, for command-line tools and
 * embedders without a main loop. Do not call it from a callback of the
 * thread-default main context's own loop.
 *
 * Returns: (transfer full) (nullable): the response
 */
LrsSearchResponse *
lrs_search_service_search_sync(
	LrsSearchService  *self,
	LrsQuery          *query,
	LrsLens           *lens,
	GCancellable      *cancellable,
	GError           **error
){
	g_autoptr(GMainContext) context = g_main_context_new();
	SyncData data;
	LrsSearchResponse *response;

	g_main_context_push_thread_default(context);
	data.loop = g_main_loop_new(context, FALSE);
	data.result = NULL;
	lrs_search_service_search_async(self, query, lens, cancellable, on_sync_done, &data);
	if (data.result == NULL)
		g_main_loop_run(data.loop);
	response = lrs_search_service_search_finish(self, data.result, error);
	g_object_unref(data.result);
	g_main_loop_unref(data.loop);
	/* fire-and-forget work queued on this context (HTTP stream closes)
	 * must finish here, or it and the context are stranded */
	while (g_main_context_iteration(context, FALSE))
		;
	g_main_context_pop_thread_default(context);
	return response;
}
