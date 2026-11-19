/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-model.h - the boxed value types every surface shares */

#ifndef LRS_MODEL_H
#define LRS_MODEL_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <glib-object.h>
#include "lrs-types.h"

G_BEGIN_DECLS

/**
 * LRS_QUERY_MAX_LENGTH:
 *
 * Longest accepted query text in bytes.
 */
#define LRS_QUERY_MAX_LENGTH (1024)

/**
 * LRS_QUERY_MAX_PAGE:
 *
 * Highest page number a query may request.
 */
#define LRS_QUERY_MAX_PAGE (50)

/* ------------------------------------------------------------------------ */
/* LrsQuery                                                                 */
/* ------------------------------------------------------------------------ */

/**
 * LrsQuery:
 * @text: the query text as entered
 * @category: which kind of results to search for
 * @page: 1-based page number
 * @limit: maximum results to return, 0 for the configured default
 * @language: (nullable): preferred language tag such as "en-US"
 * @safesearch: safe-search level
 * @time_range: recency restriction
 * @engines: (nullable) (array zero-terminated=1): only these engine ids
 * @disabled_engines: (nullable) (array zero-terminated=1): never these engine ids
 * @no_cache: bypass cached engine responses
 * @infoboxes: compute infoboxes (only ever done for page 1)
 * @confidential: set by the search service when an engine it uses is
 *   confidential (it has a token, or "confidential: true"): the results
 *   may be private data, so modules that send results to another service
 *   (a relevance model, an AI summary) leave the search alone
 * @constraints: (nullable) (element-type LrsConstraint): structured
 *   conditions (site, filetype, dates, ...) engines translate into their
 *   own operators, and the search service checks on the results of the
 *   engines that cannot; see lrs_query_add_constraint()
 *
 * A search request. Reference counted; fill it in before submitting it
 * and treat it as immutable once a search holds a reference.
 */
struct _LrsQuery
{
	gchar          *text;
	LrsCategory     category;
	guint           page;
	guint           limit;
	gchar          *language;
	LrsSafesearch   safesearch;
	LrsTimeRange    time_range;
	gchar         **engines;
	gchar         **disabled_engines;
	gboolean        no_cache;
	gboolean        infoboxes;
	gboolean        confidential;
	GPtrArray      *constraints;

	/*< private >*/
	gint            ref_count;
};

/**
 * LRS_QUERY_MAX_CONSTRAINTS:
 *
 * The most constraints one query may carry.
 */
#define LRS_QUERY_MAX_CONSTRAINTS (32)

GType lrs_query_get_type(void) G_GNUC_CONST;
#define LRS_TYPE_QUERY (lrs_query_get_type())

LrsQuery *
lrs_query_new(
	const gchar  *text
);

LrsQuery *
lrs_query_ref(
	LrsQuery  *self
);

void
lrs_query_unref(
	LrsQuery  *self
);

LrsQuery *
lrs_query_copy(
	const LrsQuery  *self
);

void
lrs_query_set_text(
	LrsQuery     *self,
	const gchar  *text
);

void
lrs_query_set_engines(
	LrsQuery            *self,
	const gchar * const *engines
);

void
lrs_query_set_disabled_engines(
	LrsQuery            *self,
	const gchar * const *engines
);

void
lrs_query_set_language(
	LrsQuery     *self,
	const gchar  *language
);

void
lrs_query_add_constraint(
	LrsQuery       *self,
	LrsConstraint  *constraint
);

guint
lrs_query_extract_operators(
	LrsQuery  *self
);

gboolean
lrs_query_validate(
	const LrsQuery  *self,
	GError         **error
);

gboolean
lrs_query_wants_engine(
	const LrsQuery  *self,
	const gchar     *engine_id
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LrsQuery, lrs_query_unref)

/* ------------------------------------------------------------------------ */
/* LrsResult                                                                */
/* ------------------------------------------------------------------------ */

/**
 * LrsResult:
 * @url: the result's target URL
 * @normalized_url: (nullable): canonical form used for deduplication
 * @title: the result title, plain text
 * @snippet: (nullable): the descriptive excerpt, plain text
 * @thumbnail: (nullable): thumbnail image URL
 * @image: (nullable): full-size media URL (images category)
 * @published: (nullable): publication date as given by the engine
 * @author: (nullable): author, channel or owner
 * @category: category the result was found for
 * @engines: (element-type utf8): ids of the engines that returned it
 * @position: 1-based rank within the first engine that returned it
 * @score: merged relevance score; higher ranks first
 * @extra: (element-type utf8 utf8): engine-specific facts (stars, version, duration)
 * @relevance: probability (0-1) that the result is about the query, as
 *   judged by a relevance filter (the decide module); -1 when not judged
 * @hidden_by: (nullable): set by a result filter that hid the result
 *   (see lrs_result_hide()); the search moves it to
 *   #LrsSearchResponse.hidden instead of showing it
 *
 * One search result. Reference counted. Text fields are plain text:
 * engines strip markup when parsing, and every renderer escapes.
 */
struct _LrsResult
{
	gchar        *url;
	gchar        *normalized_url;
	gchar        *title;
	gchar        *snippet;
	gchar        *thumbnail;
	gchar        *image;
	gchar        *published;
	gchar        *author;
	LrsCategory   category;
	GPtrArray    *engines;
	guint         position;
	gdouble       score;
	GHashTable   *extra;
	gdouble       relevance;
	gchar        *hidden_by;

	/*< private >*/
	gint          ref_count;
};

GType lrs_result_get_type(void) G_GNUC_CONST;
#define LRS_TYPE_RESULT (lrs_result_get_type())

LrsResult *
lrs_result_new(
	const gchar  *url,
	const gchar  *title,
	const gchar  *snippet
);

LrsResult *
lrs_result_ref(
	LrsResult  *self
);

void
lrs_result_unref(
	LrsResult  *self
);

LrsResult *
lrs_result_copy(
	const LrsResult  *self
);

void
lrs_result_add_engine(
	LrsResult    *self,
	const gchar  *engine_id
);

gboolean
lrs_result_has_engine(
	const LrsResult  *self,
	const gchar      *engine_id
);

void
lrs_result_set_extra(
	LrsResult    *self,
	const gchar  *key,
	const gchar  *value
);

const gchar *
lrs_result_get_extra(
	const LrsResult  *self,
	const gchar      *key
);

gboolean
lrs_result_get_published_time(
	const LrsResult  *self,
	gint64           *out_usec
);

gboolean
lrs_parse_published(
	const gchar  *text,
	gint64        now,
	gint64       *out_usec
);

void
lrs_result_hide(
	LrsResult    *self,
	const gchar  *by
);

void
lrs_result_set_string(
	gchar       **field,
	const gchar  *value
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LrsResult, lrs_result_unref)

/* ------------------------------------------------------------------------ */
/* LrsInfobox                                                               */
/* ------------------------------------------------------------------------ */

/**
 * LrsInfobox:
 * @provider: id of the provider that produced it, e.g. "calculator"
 * @title: heading
 * @subtitle: (nullable): secondary heading
 * @body: (nullable): plain-text body
 * @url: (nullable): "read more" link
 * @image: (nullable): image URL
 * @swatch: (nullable): a validated "#rrggbb" colour to display
 * @fact_keys: (element-type utf8): fact labels, parallel to @fact_values
 * @fact_values: (element-type utf8): fact values, parallel to @fact_keys
 *
 * An instant answer shown beside the results. Plain text only, so no
 * provider can inject markup into a page.
 */
struct _LrsInfobox
{
	gchar      *provider;
	gchar      *title;
	gchar      *subtitle;
	gchar      *body;
	gchar      *url;
	gchar      *image;
	gchar      *swatch;
	GPtrArray  *fact_keys;
	GPtrArray  *fact_values;

	/*< private >*/
	gint        ref_count;
};

GType lrs_infobox_get_type(void) G_GNUC_CONST;
#define LRS_TYPE_INFOBOX (lrs_infobox_get_type())

LrsInfobox *
lrs_infobox_new(
	const gchar  *provider,
	const gchar  *title
);

LrsInfobox *
lrs_infobox_ref(
	LrsInfobox  *self
);

void
lrs_infobox_unref(
	LrsInfobox  *self
);

void
lrs_infobox_add_fact(
	LrsInfobox   *self,
	const gchar  *key,
	const gchar  *value
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LrsInfobox, lrs_infobox_unref)

/* ------------------------------------------------------------------------ */
/* LrsEngineStatus                                                          */
/* ------------------------------------------------------------------------ */

/**
 * LrsEngineStatus:
 * @engine_id: the engine id
 * @engine_name: (nullable): display name
 * @state: the outcome
 * @http_status: HTTP status, 0 when no response arrived
 * @n_results: number of results parsed
 * @elapsed_ms: wall time spent on this engine
 * @cached: the response came from the cache
 * @message: (nullable): human-readable detail for failures
 *
 * Per-engine outcome of one search, reported to every surface so users
 * and agents can see which sources answered.
 */
struct _LrsEngineStatus
{
	gchar           *engine_id;
	gchar           *engine_name;
	LrsEngineState   state;
	guint            http_status;
	guint            n_results;
	gint64           elapsed_ms;
	gboolean         cached;
	gchar           *message;

	/*< private >*/
	gint             ref_count;
};

GType lrs_engine_status_get_type(void) G_GNUC_CONST;
#define LRS_TYPE_ENGINE_STATUS (lrs_engine_status_get_type())

LrsEngineStatus *
lrs_engine_status_new(
	const gchar     *engine_id,
	LrsEngineState   state
);

LrsEngineStatus *
lrs_engine_status_ref(
	LrsEngineStatus  *self
);

void
lrs_engine_status_unref(
	LrsEngineStatus  *self
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LrsEngineStatus, lrs_engine_status_unref)

/* ------------------------------------------------------------------------ */
/* LrsSearchResponse                                                        */
/* ------------------------------------------------------------------------ */

/**
 * LrsSearchResponse:
 * @query: the query that was answered (after bang processing)
 * @results: (element-type LrsResult): merged, ranked results
 * @infoboxes: (element-type LrsInfobox): instant answers
 * @statuses: (element-type LrsEngineStatus): one entry per selected engine
 * @suggestions: (element-type utf8): related query suggestions
 * @hidden: (element-type LrsResult): results a filter hid (each with
 *   @hidden_by set), best first; not counted in @results or the page size
 * @warnings: (element-type utf8): one line per part of the search that
 *   degraded without failing it, e.g. a result filter that could not run
 *   ("relevance filter off: typesafe / jev-latest is out of credits");
 *   every surface shows them so a worse answer is never silent
 * @redirect: (nullable): a bang resolved to this URL; no search was run
 * @elapsed_ms: total wall time
 * @created: UNIX time the response was produced
 *
 * Everything one search produced. Every surface (HTML, REST, CLI)
 * renders this same value.
 */
struct _LrsSearchResponse
{
	LrsQuery    *query;
	GPtrArray   *results;
	GPtrArray   *infoboxes;
	GPtrArray   *statuses;
	GPtrArray   *suggestions;
	GPtrArray   *hidden;
	GPtrArray   *warnings;
	gchar       *redirect;
	gint64       elapsed_ms;
	gint64       created;

	/*< private >*/
	gint         ref_count;
};

GType lrs_search_response_get_type(void) G_GNUC_CONST;
#define LRS_TYPE_SEARCH_RESPONSE (lrs_search_response_get_type())

LrsSearchResponse *
lrs_search_response_new(
	LrsQuery  *query
);

LrsSearchResponse *
lrs_search_response_ref(
	LrsSearchResponse  *self
);

void
lrs_search_response_unref(
	LrsSearchResponse  *self
);

void
lrs_search_response_add_warning(
	LrsSearchResponse  *self,
	const gchar        *text
);

guint
lrs_search_response_count_failed(
	const LrsSearchResponse  *self
);

gboolean
lrs_search_response_all_failed(
	const LrsSearchResponse  *self
);

gchar *
lrs_search_response_describe_hidden(
	const LrsSearchResponse  *self
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LrsSearchResponse, lrs_search_response_unref)

G_END_DECLS

#endif /* LRS_MODEL_H */
