/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* research-run.h - one research run: search, read the pages, a cited answer */

#ifndef LRS_RESEARCH_RUN_H
#define LRS_RESEARCH_RUN_H

#include <libresearch.h>

G_BEGIN_DECLS

/**
 * LRS_RESEARCH_MAX_PAGES:
 *
 * The most pages one run reads, deep or not, whatever a query asks for.
 */
#define LRS_RESEARCH_MAX_PAGES (20)

/**
 * LRS_RESEARCH_MAX_QUESTION:
 *
 * The longest question, in bytes.
 */
#define LRS_RESEARCH_MAX_QUESTION (2000)

/**
 * LrsResearchOptions:
 * @pages: the pages read in the first round (1 to LRS_RESEARCH_MAX_PAGES)
 * @page_chars: characters kept of each page
 * @min_relevance: the relevance a judged result needs (the decide module)
 * @max_per_domain: the most sources from one host; 0 for no limit
 * @concurrency: pages fetched at once
 * @deep: run a second round of searches the model writes
 * @deep_queries: how many follow-up searches a deep run makes
 * @max_tokens: the answer length cap
 * @timeout: seconds each model answer may take
 * @archive_fallback: read a page that is gone or unreachable from its
 *   newest Wayback Machine copy (archive.wayback_url)
 * @cache_max_age: the oldest personal index copy of a page used instead of
 *   fetching it, in seconds; 0 for any age, -1 to never use the index
 * @system_prompt: (nullable): instructions replacing the built-in ones
 *
 * How one run works. The module fills these from modules.research and
 * caps what a query or request may change.
 */
typedef struct
{
	guint          pages;
	glong          page_chars;
	gdouble        min_relevance;
	guint          max_per_domain;
	guint          concurrency;
	gboolean       deep;
	guint          deep_queries;
	gint           max_tokens;
	guint          timeout;
	gint64         cache_max_age;
	gboolean       archive_fallback;
	const gchar   *system_prompt;
} LrsResearchOptions;

/**
 * LrsResearchPhase:
 * @LRS_RESEARCH_PHASE_PENDING: not started
 * @LRS_RESEARCH_PHASE_SEARCHING: searching for the question
 * @LRS_RESEARCH_PHASE_PLANNING: a deep run: the model writes follow-up
 *   searches, which then run
 * @LRS_RESEARCH_PHASE_READING: reading the chosen pages
 * @LRS_RESEARCH_PHASE_WRITING: the model writes the answer
 * @LRS_RESEARCH_PHASE_DONE: the answer is complete
 * @LRS_RESEARCH_PHASE_FAILED: the run failed; see lrs_research_run_get_error()
 *
 * Where a run is.
 */
typedef enum
{
	LRS_RESEARCH_PHASE_PENDING = 0,
	LRS_RESEARCH_PHASE_SEARCHING,
	LRS_RESEARCH_PHASE_PLANNING,
	LRS_RESEARCH_PHASE_READING,
	LRS_RESEARCH_PHASE_WRITING,
	LRS_RESEARCH_PHASE_DONE,
	LRS_RESEARCH_PHASE_FAILED
} LrsResearchPhase;

const gchar *
lrs_research_phase_to_string(
	LrsResearchPhase  phase
);

/**
 * LrsResearchSource:
 * @n: its citation number, from 1
 * @result: the search result it came from
 * @query: the search that found it (the question, or a follow-up)
 * @text: (nullable): the text read from the page; %NULL when it could not
 *   be read and the model saw the snippet only
 * @from_index: the text came from the personal index, not the network
 * @archive_url: (nullable): the Wayback Machine copy the text came from,
 *   when the live page was gone or unreachable
 * @cited: the answer cites it
 *
 * One numbered source of a run.
 */
typedef struct
{
	guint       n;
	LrsResult  *result;
	gchar      *query;
	gchar      *text;
	gboolean    from_index;
	gchar      *archive_url;
	gboolean    cited;
} LrsResearchSource;

/**
 * LRS_RESEARCH_MAX_FOLLOW_UP:
 *
 * The longest follow-up question, in bytes.
 */
#define LRS_RESEARCH_MAX_FOLLOW_UP (2000)

/**
 * LrsResearchFollowUp:
 * @question: the question asked after the answer
 * @answer: the model's answer so far, Markdown citing the run's sources
 * @done: the answer is complete (or failed)
 * @error: (nullable): why it failed
 * @dropped: citations of sources that do not exist, removed
 *
 * One follow-up question about a finished run, answered from the same
 * sources and the conversation so far.
 */
typedef struct
{
	gchar     *question;
	GString   *answer;
	gboolean   done;
	gchar     *error;
	guint      dropped;
} LrsResearchFollowUp;

#define LRS_TYPE_RESEARCH_RUN (lrs_research_run_get_type())
G_DECLARE_FINAL_TYPE(LrsResearchRun, lrs_research_run, LRS, RESEARCH_RUN, GObject)

LrsResearchRun *
lrs_research_run_new(
	LrsContext                *context,
	GObject                   *provider,
	const gchar               *question,
	LrsQuery                  *base,
	LrsLens                   *lens,
	const LrsResearchOptions  *options
);

void
lrs_research_run_start(
	LrsResearchRun       *self,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
);

gboolean
lrs_research_run_finish(
	LrsResearchRun  *self,
	GAsyncResult    *result,
	GError         **error
);

const gchar *
lrs_research_run_get_question(
	LrsResearchRun  *self
);

LrsResearchPhase
lrs_research_run_get_phase(
	LrsResearchRun  *self
);

void
lrs_research_run_get_progress(
	LrsResearchRun  *self,
	guint           *done,
	guint           *total
);

const gchar *
lrs_research_run_get_answer(
	LrsResearchRun  *self
);

GPtrArray *
lrs_research_run_get_sources(
	LrsResearchRun  *self
);

GPtrArray *
lrs_research_run_get_queries(
	LrsResearchRun  *self
);

guint
lrs_research_run_get_dropped_citations(
	LrsResearchRun  *self
);

const GError *
lrs_research_run_get_error(
	LrsResearchRun  *self
);

gint64
lrs_research_run_get_elapsed_ms(
	LrsResearchRun  *self
);

void
lrs_research_run_ask_async(
	LrsResearchRun       *self,
	const gchar          *question,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
);

gboolean
lrs_research_run_ask_finish(
	LrsResearchRun  *self,
	GAsyncResult    *result,
	GError         **error
);

GPtrArray *
lrs_research_run_get_follow_ups(
	LrsResearchRun  *self
);

gboolean
lrs_research_run_is_answering(
	LrsResearchRun  *self
);

gboolean
lrs_research_run_is_deep(
	LrsResearchRun  *self
);

GPtrArray *
lrs_research_run_get_cited_results(
	LrsResearchRun  *self
);

/* ------------------------------------------------------------------------ */
/* Pieces, exposed for the tests                                            */
/* ------------------------------------------------------------------------ */

gchar *
lrs_research_check_citations(
	const gchar  *answer,
	guint         n_sources,
	gboolean     *cited,
	guint        *dropped
);

GPtrArray *
lrs_research_parse_queries(
	const gchar  *text,
	guint         max
);

GPtrArray *
lrs_research_pick_sources(
	GPtrArray    *pool,
	const gchar  *question,
	GHashTable   *taken,
	GHashTable   *per_host,
	guint         max,
	guint         max_per_domain,
	gdouble       min_relevance
);

G_END_DECLS

#endif /* LRS_RESEARCH_RUN_H */
