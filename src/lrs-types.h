/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-types.h - forward declarations and shared enumerations */

#ifndef LRS_TYPES_H
#define LRS_TYPES_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

typedef struct _LrsQuery            LrsQuery;
typedef struct _LrsConstraint       LrsConstraint;
typedef struct _LrsResult           LrsResult;
typedef struct _LrsInfobox          LrsInfobox;
typedef struct _LrsEngineStatus     LrsEngineStatus;
typedef struct _LrsSearchResponse   LrsSearchResponse;
typedef struct _LrsExtractResult    LrsExtractResult;
typedef struct _LrsConfig           LrsConfig;
typedef struct _LrsCache            LrsCache;
typedef struct _LrsHttpClient       LrsHttpClient;
typedef struct _LrsProxyPool        LrsProxyPool;
typedef struct _LrsEngine           LrsEngine;
typedef struct _LrsEngineHealth     LrsEngineHealth;
typedef struct _LrsBangTable        LrsBangTable;
typedef struct _LrsLens             LrsLens;
typedef struct _LrsModule           LrsModule;
typedef struct _LrsModuleManager    LrsModuleManager;
typedef struct _LrsContext          LrsContext;
typedef struct _LrsSearchService    LrsSearchService;

/**
 * LrsCategory:
 * @LRS_CATEGORY_WEB: general web pages
 * @LRS_CATEGORY_IMAGES: images
 * @LRS_CATEGORY_VIDEOS: videos
 * @LRS_CATEGORY_NEWS: news articles
 * @LRS_CATEGORY_CODE: code, repositories, packages and IT reference
 *
 * The kind of results a query asks for. An engine declares the categories
 * it can answer; the search service only queries engines that match.
 */
typedef enum
{
	LRS_CATEGORY_WEB = 0,
	LRS_CATEGORY_IMAGES,
	LRS_CATEGORY_VIDEOS,
	LRS_CATEGORY_NEWS,
	LRS_CATEGORY_CODE
} LrsCategory;

/**
 * LRS_CATEGORY_COUNT:
 *
 * Number of #LrsCategory values.
 */
#define LRS_CATEGORY_COUNT (5)

/**
 * LrsSafesearch:
 * @LRS_SAFESEARCH_OFF: no filtering
 * @LRS_SAFESEARCH_MODERATE: the engine's moderate filtering
 * @LRS_SAFESEARCH_STRICT: the engine's strict filtering
 *
 * Safe-search level forwarded to engines that support one.
 */
typedef enum
{
	LRS_SAFESEARCH_OFF = 0,
	LRS_SAFESEARCH_MODERATE,
	LRS_SAFESEARCH_STRICT
} LrsSafesearch;

/**
 * LrsFetchArchive:
 * @LRS_FETCH_ARCHIVE_NEVER: fetch the live page only
 * @LRS_FETCH_ARCHIVE_FALLBACK: fetch the live page; when it is gone,
 *   unreachable or refused, read the Wayback Machine's latest copy instead
 * @LRS_FETCH_ARCHIVE_ONLY: read the Wayback Machine's latest copy directly
 *
 * Whether lrs_context_fetch_archive_async() may use an archived copy.
 */
typedef enum
{
	LRS_FETCH_ARCHIVE_NEVER = 0,
	LRS_FETCH_ARCHIVE_FALLBACK,
	LRS_FETCH_ARCHIVE_ONLY
} LrsFetchArchive;

/**
 * LrsTimeRange:
 * @LRS_TIME_RANGE_ANY: no restriction
 * @LRS_TIME_RANGE_DAY: the past day
 * @LRS_TIME_RANGE_WEEK: the past week
 * @LRS_TIME_RANGE_MONTH: the past month
 * @LRS_TIME_RANGE_YEAR: the past year
 *
 * Recency restriction forwarded to engines that support one.
 */
typedef enum
{
	LRS_TIME_RANGE_ANY = 0,
	LRS_TIME_RANGE_DAY,
	LRS_TIME_RANGE_WEEK,
	LRS_TIME_RANGE_MONTH,
	LRS_TIME_RANGE_YEAR
} LrsTimeRange;

/**
 * LrsEngineState:
 * @LRS_ENGINE_STATE_OK: the engine answered and results were parsed
 * @LRS_ENGINE_STATE_EMPTY: the engine answered with no results
 * @LRS_ENGINE_STATE_BLOCKED: the engine refused (captcha, 403, 429)
 * @LRS_ENGINE_STATE_TIMEOUT: the engine did not answer in time
 * @LRS_ENGINE_STATE_FETCH_ERROR: transport or HTTP failure
 * @LRS_ENGINE_STATE_PARSE_MISMATCH: the page no longer matches the parser
 * @LRS_ENGINE_STATE_SUSPENDED: skipped because of recent failures
 * @LRS_ENGINE_STATE_CANCELLED: the search was cancelled
 *
 * Outcome of one engine for one search.
 */
typedef enum
{
	LRS_ENGINE_STATE_OK = 0,
	LRS_ENGINE_STATE_EMPTY,
	LRS_ENGINE_STATE_BLOCKED,
	LRS_ENGINE_STATE_TIMEOUT,
	LRS_ENGINE_STATE_FETCH_ERROR,
	LRS_ENGINE_STATE_PARSE_MISMATCH,
	LRS_ENGINE_STATE_SUSPENDED,
	LRS_ENGINE_STATE_CANCELLED
} LrsEngineState;

/**
 * LrsOutputFormat:
 * @LRS_OUTPUT_FORMAT_JSON: the versioned JSON document
 * @LRS_OUTPUT_FORMAT_JSONL: one JSON object per result line
 * @LRS_OUTPUT_FORMAT_YAML: the JSON document rendered as YAML
 * @LRS_OUTPUT_FORMAT_CSV: one CSV row per result
 * @LRS_OUTPUT_FORMAT_RSS: an RSS 2.0 channel
 * @LRS_OUTPUT_FORMAT_PLAIN: compact human/LLM-readable text
 *
 * Serialization formats shared by the CLI and the REST API.
 */
typedef enum
{
	LRS_OUTPUT_FORMAT_JSON = 0,
	LRS_OUTPUT_FORMAT_JSONL,
	LRS_OUTPUT_FORMAT_YAML,
	LRS_OUTPUT_FORMAT_CSV,
	LRS_OUTPUT_FORMAT_RSS,
	LRS_OUTPUT_FORMAT_PLAIN
} LrsOutputFormat;

GType lrs_category_get_type(void) G_GNUC_CONST;
GType lrs_safesearch_get_type(void) G_GNUC_CONST;
GType lrs_time_range_get_type(void) G_GNUC_CONST;
GType lrs_engine_state_get_type(void) G_GNUC_CONST;
GType lrs_output_format_get_type(void) G_GNUC_CONST;
GType lrs_fetch_archive_get_type(void) G_GNUC_CONST;

#define LRS_TYPE_CATEGORY      (lrs_category_get_type())
#define LRS_TYPE_SAFESEARCH    (lrs_safesearch_get_type())
#define LRS_TYPE_TIME_RANGE    (lrs_time_range_get_type())
#define LRS_TYPE_ENGINE_STATE  (lrs_engine_state_get_type())
#define LRS_TYPE_OUTPUT_FORMAT (lrs_output_format_get_type())
#define LRS_TYPE_FETCH_ARCHIVE (lrs_fetch_archive_get_type())

const gchar *
lrs_category_to_string(
	LrsCategory  category
);

gboolean
lrs_category_from_string(
	const gchar  *text,
	LrsCategory  *out_category
);

const gchar *
lrs_fetch_archive_to_string(
	LrsFetchArchive  mode
);

gboolean
lrs_fetch_archive_from_string(
	const gchar      *text,
	LrsFetchArchive  *out_mode
);

const gchar *
lrs_safesearch_to_string(
	LrsSafesearch  level
);

gboolean
lrs_safesearch_from_string(
	const gchar    *text,
	LrsSafesearch  *out_level
);

const gchar *
lrs_time_range_to_string(
	LrsTimeRange  range
);

gboolean
lrs_time_range_from_string(
	const gchar   *text,
	LrsTimeRange  *out_range
);

const gchar *
lrs_engine_state_to_string(
	LrsEngineState  state
);

gboolean
lrs_engine_state_from_string(
	const gchar     *text,
	LrsEngineState  *out_state
);

gboolean
lrs_engine_state_is_failure(
	LrsEngineState  state
);

const gchar *
lrs_output_format_to_string(
	LrsOutputFormat  format
);

gboolean
lrs_output_format_from_string(
	const gchar      *text,
	LrsOutputFormat  *out_format
);

G_END_DECLS

#endif /* LRS_TYPES_H */
