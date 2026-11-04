/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* research-run.c - one research run: search, read the pages, a cited answer */

#include "research-run.h"
#include "ai-render.h"
#include "ai-setup.h"

#include <ai-glib.h>
#include <string.h>

/*
 * A run answers one question from the web, with every statement cited:
 *
 *   searching  the question is searched like any other query (its base
 *              query's engines and category, the visitor's lens); a
 *              confidential result set ends the run, since its pages
 *              would go to the AI provider
 *   planning   deep runs only: the model reads the question and the top
 *              results and writes up to deep_queries follow-up searches,
 *              which run at once; a failure here only makes the run
 *              shallow
 *   reading    the chosen sources are read, concurrency at a time: from
 *              the personal index when it holds a fresh copy, otherwise
 *              through the SSRF-guarded fetch (which the index module
 *              records), falling back to the page's newest Wayback
 *              Machine copy when it is gone or unreachable
 *              (archive_fallback); an unreadable page leaves its snippet
 *   writing    the model writes the answer from the numbered sources,
 *              streamed into the run as it arrives
 *   done       the citation check runs on the final answer: a citation
 *              of a source that does not exist is removed and counted,
 *              and each source is marked cited or not
 *
 * Sources: the first round takes `pages` results (by relevance when the
 * decide module judged them, otherwise by rank), at most max_per_domain
 * per host and never the same URL twice. A deep run adds up to `pages`
 * more from the follow-up searches, shared among them. The whole run
 * never reads more than LRS_RESEARCH_MAX_PAGES pages.
 *
 * The run emits "changed" whenever its phase, progress or answer moves,
 * so the web page and the CLI can show it while it works.
 */

/* results shown to the model when it plans follow-up searches */
#define PLAN_RESULTS (8)
/* the longest follow-up search the model may write, in bytes */
#define MAX_FOLLOW_UP (200)

#define PLAN_SYSTEM_PROMPT \
	"You plan web searches for a research assistant. You get a question and the results " \
	"of a first search. Write follow-up searches that would find what the first results " \
	"miss: other angles, primary sources, recent data, opposing views. Answer with only " \
	"a JSON array of search query strings and nothing else: no prose, no code fence."

struct _LrsResearchRun
{
	GObject              parent_instance;

	LrsContext          *context;
	GObject             *provider;
	LrsModule           *index;          /* nullable: the active index module */
	gchar               *question;
	LrsQuery            *base;           /* nullable */
	LrsLens             *lens;           /* nullable */
	LrsResearchOptions   options;
	gchar               *system_prompt;  /* nullable: the options' copy */

	LrsResearchPhase     phase;
	GPtrArray           *pool;           /* LrsResult, the first round's */
	GPtrArray           *sources;        /* LrsResearchSource */
	GPtrArray           *queries;        /* gchar: the question, then follow-ups */
	GPtrArray           *follow_up_responses;    /* LrsSearchResponse, NULL entries failed */
	GHashTable          *taken;          /* normalized URL set */
	GHashTable          *per_host;       /* host -> sources taken */
	GString             *answer;
	guint                dropped;
	gchar               *prompt;         /* the writing prompt, kept for follow-ups */
	GPtrArray           *follow_ups;     /* LrsResearchFollowUp */
	gboolean             answering;      /* a follow-up is being written */
	GError              *error;
	gint64               started;
	gint64               finished;
	guint                done;           /* progress in this phase */
	guint                total;
	guint                next_fetch;
	guint                pending;

	GTask               *task;           /* nullable: while running */
	GCancellable        *cancellable;
};

enum
{
	SIGNAL_CHANGED,
	N_SIGNALS
};

enum
{
	PROP_0,
	PROP_PHASE,
	PROP_DONE,
	PROP_TOTAL,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

static guint signals[N_SIGNALS];

G_DEFINE_FINAL_TYPE(LrsResearchRun, lrs_research_run, G_TYPE_OBJECT)

/* ------------------------------------------------------------------------ */
/* Sources                                                                  */
/* ------------------------------------------------------------------------ */

static void
source_free(
	gpointer  data
){
	LrsResearchSource *source = data;

	lrs_result_unref(source->result);
	g_free(source->query);
	g_free(source->text);
	g_free(source->archive_url);
	g_free(source);
}

/**
 * lrs_research_phase_to_string:
 * @phase: a phase
 *
 * Returns: (transfer none): the phase's name: "pending", "searching",
 *   "planning", "reading", "writing", "done" or "failed"
 */
const gchar *
lrs_research_phase_to_string(
	LrsResearchPhase  phase
){
	static const gchar * const names[] = {
		"pending", "searching", "planning", "reading", "writing", "done", "failed"
	};

	return (guint)phase < G_N_ELEMENTS(names) ? names[phase] : "unknown";
}

/* The host a source counts against for max_per_domain, lower case. */
static gchar *
source_host(
	LrsResult  *result
){
	g_autofree gchar *host = lrs_url_get_host(result->url);

	return host != NULL ? g_ascii_strdown(host, -1) : g_strdup("");
}

/* Words too common to tell whether a result is about the question. */
static const gchar * const stop_words[] = {
	"about", "after", "also", "been", "before", "being", "best", "does", "doing", "each", "from", "have",
	"into", "just", "like", "more", "most", "much", "only", "other", "over", "should", "some", "such", "than",
	"that", "their", "them", "then", "there", "these", "they", "this", "used", "using", "very", "what", "when",
	"where", "which", "while", "will", "with", "would", "your", NULL
};

/* The question's telling words: folded, four letters or more, no stop words. */
static GStrv
question_words(
	const gchar  *question
){
	g_auto(GStrv) tokens = question != NULL ? g_str_tokenize_and_fold(question, NULL, NULL) : NULL;
	g_autoptr(GStrvBuilder) builder = g_strv_builder_new();
	guint i;

	for (i = 0; tokens != NULL && tokens[i] != NULL; i++)
		if (g_utf8_strlen(tokens[i], -1) >= 4 && !g_strv_contains(stop_words, tokens[i]))
			g_strv_builder_add(builder, tokens[i]);
	return g_strv_builder_end(builder);
}

/* Whether @r looks like it answers anything: not a site's front page, and
 * (when the question has telling words) sharing one of them. */
static gboolean
on_topic(
	LrsResult    *r,
	GStrv         words
){
	g_autoptr(GUri) uri = g_uri_parse(r->url, G_URI_FLAGS_NONE, NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *folded = NULL;
	const gchar *path;
	guint i;

	path = uri != NULL ? g_uri_get_path(uri) : NULL;
	if (uri != NULL && (path == NULL || path[0] == '\0' || strcmp(path, "/") == 0) && g_uri_get_query(uri) == NULL)
		return FALSE;
	if (words == NULL || words[0] == NULL)
		return TRUE;
	text = g_strjoin(" ", r->title != NULL ? r->title : "", r->snippet != NULL ? r->snippet : "", r->url, NULL);
	folded = g_utf8_casefold(text, -1);
	for (i = 0; words[i] != NULL; i++)
		if (strstr(folded, words[i]) != NULL)
			return TRUE;
	return FALSE;
}

/**
 * lrs_research_pick_sources:
 * @pool: (element-type LrsResult): ranked results, best first
 * @question: (nullable): the question, to prefer results about it
 * @taken: (element-type utf8 gboolean): normalized URLs already chosen;
 *   the picked ones are added
 * @per_host: (element-type utf8 guint): sources chosen per host; updated
 * @max: the most sources to pick
 * @max_per_domain: the most sources per host overall; 0 for no limit
 * @min_relevance: the relevance a judged result needs
 *
 * The next sources of a run from @pool: relevant ones first when a
 * relevance filter judged them (lrs_ai_research_select()), never a URL
 * already taken, and no more than @max_per_domain from one host. Without
 * judgments, results that look on topic come first: not a site's front
 * page, and sharing a telling word with @question; the others only fill
 * what is left.
 *
 * Returns: (transfer container) (element-type LrsResult): the picks
 */
GPtrArray *
lrs_research_pick_sources(
	GPtrArray    *pool,
	const gchar  *question,
	GHashTable   *taken,
	GHashTable   *per_host,
	guint         max,
	guint         max_per_domain,
	gdouble       min_relevance
){
	GPtrArray *out = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_result_unref);
	g_autoptr(GPtrArray) ranked = NULL;
	g_auto(GStrv) words = question_words(question);
	gboolean judged = FALSE;
	guint pass;
	guint i;

	/* every qualifying result in preference order, then the caps */
	ranked = lrs_ai_research_select(pool, pool->len, min_relevance, &judged);
	for (pass = judged ? 1 : 0; pass < 2; pass++) {
		for (i = 0; i < ranked->len && out->len < max; i++) {
			LrsResult *r = g_ptr_array_index(ranked, i);
			const gchar *key = r->normalized_url != NULL ? r->normalized_url : r->url;
			g_autofree gchar *host = NULL;
			guint count;

			if (r->url == NULL || !lrs_url_is_http(r->url) || g_hash_table_contains(taken, key))
				continue;
			/* the first pass takes only results that look on topic */
			if (pass == 0 && !on_topic(r, words))
				continue;
			host = source_host(r);
			count = GPOINTER_TO_UINT(g_hash_table_lookup(per_host, host));
			if (max_per_domain > 0 && count >= max_per_domain)
				continue;
			g_hash_table_add(taken, g_strdup(key));
			g_hash_table_replace(per_host, g_steal_pointer(&host), GUINT_TO_POINTER(count + 1));
			g_ptr_array_add(out, lrs_result_ref(r));
		}
	}
	return out;
}

/* Adds @picked to the run's sources, numbered in order. */
static void
add_sources(
	LrsResearchRun  *self,
	GPtrArray       *picked,
	const gchar     *query
){
	guint i;

	for (i = 0; i < picked->len && self->sources->len < LRS_RESEARCH_MAX_PAGES; i++) {
		LrsResearchSource *source = g_new0(LrsResearchSource, 1);

		source->n = self->sources->len + 1;
		source->result = lrs_result_ref(g_ptr_array_index(picked, i));
		source->query = g_strdup(query);
		g_ptr_array_add(self->sources, source);
	}
}

/* ------------------------------------------------------------------------ */
/* The model's answers: follow-up searches, citations                      */
/* ------------------------------------------------------------------------ */

/**
 * lrs_research_parse_queries:
 * @text: the model's answer to the planning prompt
 * @max: the most queries to keep
 *
 * The follow-up searches in @text: a JSON array of strings (anything
 * around it is ignored), or else one search per non-empty line, with list
 * markers and quotes stripped. Empty, overlong and repeated searches are
 * dropped.
 *
 * Returns: (transfer full) (element-type utf8): the searches, maybe none
 */
GPtrArray *
lrs_research_parse_queries(
	const gchar  *text,
	guint         max
){
	GPtrArray *out = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) raw = g_ptr_array_new_with_free_func(g_free);
	const gchar *start;
	const gchar *end;
	guint i;
	guint j;

	if (text == NULL)
		return out;

	/* a JSON array, as asked: the first "[" to the first "]" that closes
	 * a valid array (the model may write more brackets after it) */
	start = strchr(text, '[');
	for (end = start != NULL ? strchr(start, ']') : NULL; end != NULL && raw->len == 0; end = strchr(end + 1, ']')) {
		g_autoptr(JsonParser) parser = json_parser_new();
		g_autofree gchar *json = g_strndup(start, (gsize)(end - start + 1));
		JsonArray *array;

		if (!json_parser_load_from_data(parser, json, -1, NULL) ||
		    !JSON_NODE_HOLDS_ARRAY(json_parser_get_root(parser)))
			continue;
		array = json_node_get_array(json_parser_get_root(parser));
		for (i = 0; i < json_array_get_length(array); i++) {
			JsonNode *item = json_array_get_element(array, i);

			if (JSON_NODE_HOLDS_VALUE(item) && json_node_get_value_type(item) == G_TYPE_STRING)
				g_ptr_array_add(raw, g_strdup(json_node_get_string(item)));
		}
		break;
	}

	/* otherwise one search per line */
	if (raw->len == 0) {
		g_auto(GStrv) lines = g_strsplit(text, "\n", -1);

		for (i = 0; lines[i] != NULL; i++) {
			gchar *line = g_strstrip(lines[i]);

			line += strspn(line, "-*0123456789.) \t");
			g_ptr_array_add(raw, g_strdup(line));
		}
	}

	/* clean, bound and de-duplicate */
	for (i = 0; i < raw->len && out->len < max; i++) {
		gchar *query = g_strstrip(g_strdelimit(g_ptr_array_index(raw, i), "\"\r\n\t", ' '));
		gboolean seen = FALSE;

		if (query[0] == '\0' || strlen(query) > MAX_FOLLOW_UP || !g_utf8_validate(query, -1, NULL))
			continue;
		for (j = 0; j < out->len && !seen; j++)
			seen = g_ascii_strcasecmp(g_ptr_array_index(out, j), query) == 0;
		if (!seen)
			g_ptr_array_add(out, g_strdup(query));
	}
	return out;
}

/* Appends citation @n as "[n]" when it is in range and new in its group;
 * otherwise counts it as dropped. */
static void
cite(
	GString   *out,
	guint64    n,
	guint      n_sources,
	gboolean  *cited,
	guint     *dropped,
	GArray    *group
){
	guint i;

	if (n < 1 || n > n_sources) {
		(*dropped)++;
		return;
	}
	for (i = 0; i < group->len; i++)
		if (g_array_index(group, guint64, i) == n)
			return;
	g_array_append_val(group, n);
	g_string_append_printf(out, "[%" G_GUINT64_FORMAT "]", n);
	if (cited != NULL)
		cited[n - 1] = TRUE;
}

/**
 * lrs_research_check_citations:
 * @answer: the model's answer, in Markdown
 * @n_sources: how many numbered sources the model was given
 * @cited: (out caller-allocates) (array length=n_sources) (nullable): set
 *   to %TRUE for every source the answer cites
 * @dropped: (out) (optional): citations removed because no such source
 *   exists
 *
 * Checks every citation without asking a model. Citations are "[n]" and
 * groups such as "[1, 3]" or "[2,4,5]"; groups become separate "[n]"s
 * (which the renderers link), out-of-range numbers are removed and
 * counted, and a group left empty disappears. Anything else in brackets
 * (a Markdown link's text, "[sic]") is left as it is.
 *
 * Returns: (transfer full): the checked answer
 */
gchar *
lrs_research_check_citations(
	const gchar  *answer,
	guint         n_sources,
	gboolean     *cited,
	guint        *dropped
){
	GString *out = g_string_new(NULL);
	guint lost = 0;
	const gchar *p = answer != NULL ? answer : "";

	while (*p != '\0') {
		const gchar *q;
		gboolean group = TRUE;

		if (*p != '[') {
			g_string_append_c(out, *p++);
			continue;
		}
		/* a citation group is digits, commas and spaces only */
		for (q = p + 1; *q != ']' && *q != '\0'; q++) {
			if (!g_ascii_isdigit(*q) && *q != ',' && *q != ' ') {
				group = FALSE;
				break;
			}
		}
		if (!group || *q != ']' || q == p + 1 || strspn(p + 1, ", ") == (gsize)(q - p - 1)) {
			g_string_append_c(out, *p++);
			continue;
		}
		{
			g_autofree gchar *inside = g_strndup(p + 1, (gsize)(q - p - 1));
			g_auto(GStrv) parts = g_strsplit(inside, ",", -1);
			g_autoptr(GArray) seen = g_array_new(FALSE, FALSE, sizeof(guint64));
			guint i;

			for (i = 0; parts[i] != NULL; i++) {
				gchar *number = g_strstrip(parts[i]);

				if (number[0] == '\0')
					continue;
				/* a number too long to be a source counts as wrong */
				cite(out, strlen(number) > 6 ? 0 : g_ascii_strtoull(number, NULL, 10), n_sources, cited,
				     &lost, seen);
			}
		}
		p = q + 1;
	}
	if (dropped != NULL)
		*dropped = lost;
	return g_string_free(out, FALSE);
}

/* ------------------------------------------------------------------------ */
/* The run                                                                  */
/* ------------------------------------------------------------------------ */

static void
emit_changed(
	LrsResearchRun  *self
){
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

static void
set_phase(
	LrsResearchRun    *self,
	LrsResearchPhase   phase,
	guint              total
){
	self->phase = phase;
	self->done = 0;
	self->total = total;
	emit_changed(self);
}

/* Ends the run with @error (taken). */
static void
fail(
	LrsResearchRun  *self,
	GError          *error
){
	g_autoptr(GTask) task = g_steal_pointer(&self->task);

	g_clear_error(&self->error);
	self->error = g_error_copy(error);
	self->finished = g_get_monotonic_time();
	set_phase(self, LRS_RESEARCH_PHASE_FAILED, 0);
	g_message("research: \"%s\" failed: %s", self->question, error->message);
	if (task != NULL)
		g_task_return_error(task, error);
	else
		g_error_free(error);
}

/* The search for @text, from the run's base query. */
static LrsQuery *
make_query(
	LrsResearchRun  *self,
	const gchar     *text
){
	LrsQuery *query = self->base != NULL ? lrs_query_copy(self->base) : lrs_query_new(text);

	lrs_query_set_text(query, text);
	return query;
}

/* A search response research may use: results, nothing confidential. */
static gboolean
check_response(
	LrsSearchResponse  *response,
	GError            **error
){
	if (response->query->confidential) {
		g_set_error_literal(error, LRS_ERROR, LRS_ERROR_FORBIDDEN,
		                    "the search reached a confidential engine; research does not send its "
		                    "results to the AI provider");
		return FALSE;
	}
	if (response->redirect != NULL) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT,
		            "the question is a redirecting bang (to %s); research needs results", response->redirect);
		return FALSE;
	}
	return TRUE;
}

static void start_reading(LrsResearchRun *self);
static void read_next(LrsResearchRun *self);

/* --- writing ------------------------------------------------------------ */

static void
on_answer_delta(
	const gchar  *text,
	gpointer      user_data
){
	LrsResearchRun *self = user_data;

	g_string_append(self->answer, text);
	emit_changed(self);
}

static void
on_answer_written(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	g_autoptr(LrsResearchRun) self = user_data;
	g_autoptr(GTask) task = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *tidy = NULL;
	g_autofree gchar *checked = NULL;
	g_autofree gboolean *cited = NULL;
	guint i;

	(void)source;
	text = lrs_ai_answer_finish(result, &error);
	if (text == NULL) {
		g_prefix_error(&error, "the model did not answer: ");
		fail(self, g_steal_pointer(&error));
		return;
	}

	/* tidy (no narration, no repeated sources list), the citation check,
	 * then the final answer replaces the stream */
	tidy = lrs_ai_tidy_answer(text, TRUE);
	cited = g_new0(gboolean, MAX(self->sources->len, 1));
	checked = lrs_research_check_citations(tidy, self->sources->len, cited, &self->dropped);
	g_string_assign(self->answer, checked);
	for (i = 0; i < self->sources->len; i++)
		((LrsResearchSource *)g_ptr_array_index(self->sources, i))->cited = cited[i];
	if (self->dropped > 0)
		g_message("research: \"%s\": removed %u citation%s of sources that do not exist", self->question,
		          self->dropped, self->dropped == 1 ? "" : "s");

	self->finished = g_get_monotonic_time();
	set_phase(self, LRS_RESEARCH_PHASE_DONE, 0);
	task = g_steal_pointer(&self->task);
	if (task != NULL)
		g_task_return_boolean(task, TRUE);
}

/* Every source is read: the model writes the answer. */
static void
start_writing(
	LrsResearchRun  *self
){
	g_autoptr(GPtrArray) results = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_result_unref);
	g_autoptr(GPtrArray) excerpts = g_ptr_array_new();
	g_autofree gchar *prompt = NULL;
	GList *messages = NULL;
	const gchar *system;
	guint i;

	for (i = 0; i < self->sources->len; i++) {
		LrsResearchSource *source = g_ptr_array_index(self->sources, i);

		g_ptr_array_add(results, lrs_result_ref(source->result));
		g_ptr_array_add(excerpts, source->text);
	}
	prompt = lrs_ai_build_research_prompt(self->question, results, excerpts);
	g_free(self->prompt);
	self->prompt = g_strdup(prompt);
	system = self->system_prompt != NULL && self->system_prompt[0] != '\0' ? self->system_prompt :
		lrs_ai_research_system_prompt();
	messages = g_list_append(messages, ai_message_new_user(prompt));

	set_phase(self, LRS_RESEARCH_PHASE_WRITING, 0);
	lrs_ai_answer_async(self->provider, messages, system, self->options.max_tokens, self->options.timeout,
	                    on_answer_delta, self, self->cancellable, on_answer_written, g_object_ref(self));
	g_list_free_full(messages, g_object_unref);
}

/* --- reading ------------------------------------------------------------ */

typedef struct
{
	LrsResearchRun  *run;
	guint            index;
} ReadJob;

/* One source read (or not); the next one starts, or the writing. */
static void
source_read(
	LrsResearchRun  *self
){
	self->pending--;
	self->done++;
	emit_changed(self);
	if (g_cancellable_is_cancelled(self->cancellable)) {
		if (self->pending == 0)
			fail(self, g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "research was cancelled"));
		return;
	}
	if (self->next_fetch < self->sources->len)
		read_next(self);
	else if (self->pending == 0)
		start_writing(self);
}

static void
on_page_fetched(
	GObject       *object,
	GAsyncResult  *result,
	gpointer       user_data
){
	ReadJob *job = user_data;
	LrsResearchRun *self = job->run;
	LrsResearchSource *source = g_ptr_array_index(self->sources, job->index);
	g_autoptr(LrsExtractResult) page = NULL;
	g_autoptr(GError) error = NULL;

	page = self->options.archive_fallback ? lrs_context_fetch_archive_finish(LRS_CONTEXT(object), result, &error)
	                                      : lrs_context_fetch_finish(LRS_CONTEXT(object), result, &error);
	if (page != NULL && page->text != NULL && page->text[0] != '\0') {
		source->text = lrs_text_truncate(page->text, self->options.page_chars);
		/* the live page was gone: the text is the Wayback copy's */
		source->archive_url = g_strdup(page->archive_url);
	}
	else if (error != NULL)
		g_debug("research: [%u] %s not read: %s", source->n, source->result->url, error->message);
	source_read(self);
	g_object_unref(self);
	g_free(job);
}

/* The personal index's copy of @url when it is fresh enough, or NULL. */
static LrsExtractResult *
from_index(
	LrsResearchRun  *self,
	const gchar     *url
){
	LrsExtractResult *page = NULL;

	if (self->index == NULL || self->options.cache_max_age < 0 || !lrs_module_is_active(self->index))
		return NULL;
	g_signal_emit_by_name(self->index, "get-page", url, self->options.cache_max_age, &page);
	return page;
}

/* Starts reading sources until concurrency are in flight. */
static void
read_next(
	LrsResearchRun  *self
){
	while (self->next_fetch < self->sources->len && self->pending < self->options.concurrency) {
		guint index = self->next_fetch++;
		LrsResearchSource *source = g_ptr_array_index(self->sources, index);
		g_autoptr(LrsExtractResult) cached = from_index(self, source->result->url);
		ReadJob *job;

		self->pending++;
		if (cached != NULL && cached->text != NULL && cached->text[0] != '\0') {
			/* a fresh copy in the personal index: no fetch */
			source->text = lrs_text_truncate(cached->text, self->options.page_chars);
			source->from_index = TRUE;
			source_read(self);
			continue;
		}
		job = g_new0(ReadJob, 1);
		job->run = g_object_ref(self);
		job->index = index;
		/* a dead link is read from its newest Wayback copy when allowed */
		if (self->options.archive_fallback)
			lrs_context_fetch_archive_async(self->context, source->result->url, LRS_FETCH_ARCHIVE_FALLBACK,
			                                self->cancellable, on_page_fetched, job);
		else
			lrs_context_fetch_async(self->context, source->result->url, self->cancellable, on_page_fetched, job);
	}
}

static void
start_reading(
	LrsResearchRun  *self
){
	if (self->sources->len == 0) {
		fail(self, g_error_new(LRS_ERROR, LRS_ERROR_NOT_FOUND, "the search found no pages to read for \"%s\"",
		                       self->question));
		return;
	}
	set_phase(self, LRS_RESEARCH_PHASE_READING, self->sources->len);
	self->next_fetch = 0;
	self->pending = 0;
	read_next(self);
}

/* --- planning (deep runs) ----------------------------------------------- */

/* Every follow-up search is back: their sources join the run's. */
static void
follow_ups_done(
	LrsResearchRun  *self
){
	guint budget = MIN(self->options.pages, LRS_RESEARCH_MAX_PAGES - MIN(self->sources->len, LRS_RESEARCH_MAX_PAGES));
	guint n = 0;
	guint i;

	for (i = 0; i < self->follow_up_responses->len; i++)
		n += g_ptr_array_index(self->follow_up_responses, i) != NULL;
	/* the extra pages, shared among the searches that answered */
	for (i = 0; i < self->follow_up_responses->len && budget > 0 && n > 0; i++) {
		LrsSearchResponse *response = g_ptr_array_index(self->follow_up_responses, i);
		g_autoptr(GPtrArray) picked = NULL;
		guint share = (budget + n - 1) / n;

		if (response == NULL)
			continue;
		picked = lrs_research_pick_sources(response->results, g_ptr_array_index(self->queries, i + 1), self->taken, self->per_host, share,
		                                   self->options.max_per_domain, self->options.min_relevance);
		add_sources(self, picked, g_ptr_array_index(self->queries, i + 1));
		budget -= MIN(budget, picked->len);
		n--;
	}
	start_reading(self);
}

typedef struct
{
	LrsResearchRun  *run;
	guint            index;
} SearchJob;

static void
on_follow_up_searched(
	GObject       *object,
	GAsyncResult  *result,
	gpointer       user_data
){
	SearchJob *job = user_data;
	LrsResearchRun *self = job->run;
	g_autoptr(LrsSearchResponse) response = NULL;
	g_autoptr(GError) error = NULL;

	response = lrs_search_service_search_finish(LRS_SEARCH_SERVICE(object), result, &error);
	if (response != NULL && !check_response(response, &error))
		g_clear_pointer(&response, lrs_search_response_unref);
	if (response != NULL)
		g_ptr_array_index(self->follow_up_responses, job->index) = g_steal_pointer(&response);
	else if (error != NULL && g_error_matches(error, LRS_ERROR, LRS_ERROR_FORBIDDEN))
		/* a confidential follow-up is never read, like the first search */
		g_message("research: follow-up \"%s\" skipped: %s",
		          (const gchar *)g_ptr_array_index(self->queries, job->index + 1), error->message);
	else if (error != NULL)
		g_debug("research: follow-up search failed: %s", error->message);
	self->done++;
	emit_changed(self);
	if (--self->pending == 0) {
		if (g_cancellable_is_cancelled(self->cancellable))
			fail(self, g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "research was cancelled"));
		else
			follow_ups_done(self);
	}
	g_object_unref(self);
	g_free(job);
}

static void
on_plan_written(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	g_autoptr(LrsResearchRun) self = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	g_autoptr(GPtrArray) planned = NULL;
	g_autoptr(LrsSearchService) service = NULL;
	guint i;

	(void)source;
	text = lrs_ai_answer_finish(result, &error);
	if (g_cancellable_is_cancelled(self->cancellable)) {
		fail(self, g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "research was cancelled"));
		return;
	}
	if (text == NULL) {
		/* without follow-ups the run is simply shallow */
		g_message("research: \"%s\": no follow-up searches: %s", self->question, error->message);
		start_reading(self);
		return;
	}
	planned = lrs_research_parse_queries(text, self->options.deep_queries + 1);
	for (i = 0; i < planned->len && self->queries->len <= self->options.deep_queries; i++)
		if (g_ascii_strcasecmp(g_ptr_array_index(planned, i), self->question) != 0)
			g_ptr_array_add(self->queries, g_strdup(g_ptr_array_index(planned, i)));
	if (self->queries->len == 1) {
		start_reading(self);
		return;
	}

	/* the follow-up searches run at once */
	self->follow_up_responses = g_ptr_array_new_full(self->queries->len - 1, (GDestroyNotify)lrs_search_response_unref);
	g_ptr_array_set_size(self->follow_up_responses, self->queries->len - 1);
	self->total = self->queries->len - 1;
	self->done = 0;
	self->pending = self->total;
	emit_changed(self);
	service = lrs_search_service_new(self->context);
	for (i = 1; i < self->queries->len; i++) {
		g_autoptr(LrsQuery) query = make_query(self, g_ptr_array_index(self->queries, i));
		SearchJob *job = g_new0(SearchJob, 1);

		job->run = g_object_ref(self);
		job->index = i - 1;
		lrs_search_service_search_async(service, query, self->lens, self->cancellable, on_follow_up_searched, job);
	}
}

/* A deep run: the model writes follow-up searches from the first results. */
static void
start_planning(
	LrsResearchRun  *self
){
	GString *prompt = g_string_new(NULL);
	GList *messages = NULL;
	guint i;

	g_string_append_printf(prompt, "Question: %s\n\nFirst search results:\n", self->question);
	for (i = 0; i < self->pool->len && i < PLAN_RESULTS; i++) {
		LrsResult *r = g_ptr_array_index(self->pool, i);

		g_string_append_printf(prompt, "- %s (%s)%s%s\n", r->title != NULL ? r->title : r->url, r->url,
		                       r->snippet != NULL && r->snippet[0] != '\0' ? ": " : "",
		                       r->snippet != NULL ? r->snippet : "");
	}
	g_string_append_printf(prompt, "\nWrite up to %u follow-up web searches.", self->options.deep_queries);
	messages = g_list_append(messages, ai_message_new_user(prompt->str));
	g_string_free(prompt, TRUE);

	set_phase(self, LRS_RESEARCH_PHASE_PLANNING, 0);
	/* the answer's budget: thinking models spend tokens before they write */
	lrs_ai_answer_async(self->provider, messages, PLAN_SYSTEM_PROMPT, self->options.max_tokens, self->options.timeout,
	                    NULL, NULL,
	                    self->cancellable, on_plan_written, g_object_ref(self));
	g_list_free_full(messages, g_object_unref);
}

/* --- searching ---------------------------------------------------------- */

static void
on_searched(
	GObject       *object,
	GAsyncResult  *result,
	gpointer       user_data
){
	g_autoptr(LrsResearchRun) self = user_data;
	g_autoptr(LrsSearchResponse) response = NULL;
	g_autoptr(GPtrArray) picked = NULL;
	GError *error = NULL;
	guint i;

	response = lrs_search_service_search_finish(LRS_SEARCH_SERVICE(object), result, &error);
	if (response == NULL || !check_response(response, &error)) {
		g_prefix_error(&error, "search: ");
		fail(self, error);
		return;
	}
	for (i = 0; i < response->results->len; i++)
		g_ptr_array_add(self->pool, lrs_result_ref(g_ptr_array_index(response->results, i)));
	picked = lrs_research_pick_sources(self->pool, self->question, self->taken, self->per_host, self->options.pages,
	                                   self->options.max_per_domain, self->options.min_relevance);
	add_sources(self, picked, self->question);
	if (self->options.deep && self->options.deep_queries > 0 && self->pool->len > 0)
		start_planning(self);
	else
		start_reading(self);
}

/* ------------------------------------------------------------------------ */
/* Follow-up questions                                                      */
/* ------------------------------------------------------------------------ */

static void
follow_up_free(
	gpointer  data
){
	LrsResearchFollowUp *follow_up = data;

	g_free(follow_up->question);
	g_string_free(follow_up->answer, TRUE);
	g_free(follow_up->error);
	g_free(follow_up);
}

/* The system prompt of the run's answers (writing and follow-ups). */
static const gchar *
writing_system_prompt(
	LrsResearchRun  *self
){
	return self->system_prompt != NULL && self->system_prompt[0] != '\0' ? self->system_prompt :
		lrs_ai_research_system_prompt();
}

static void
on_follow_up_delta(
	const gchar  *text,
	gpointer      user_data
){
	LrsResearchRun *self = user_data;
	LrsResearchFollowUp *follow_up = g_ptr_array_index(self->follow_ups, self->follow_ups->len - 1);

	g_string_append(follow_up->answer, text);
	emit_changed(self);
}

static void
on_follow_up_written(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	g_autoptr(GTask) task = user_data;
	LrsResearchRun *self = g_task_get_source_object(task);
	LrsResearchFollowUp *follow_up = g_ptr_array_index(self->follow_ups, self->follow_ups->len - 1);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;

	(void)source;
	text = lrs_ai_answer_finish(result, &error);
	follow_up->done = TRUE;
	self->answering = FALSE;
	if (text == NULL) {
		follow_up->error = g_strdup_printf("the model did not answer: %s", error->message);
		emit_changed(self);
		g_task_return_error(task, g_steal_pointer(&error));
		return;
	}
	/* the same tidying and citation check as the answer, against the
	 * same sources */
	{
		g_autofree gchar *tidy = lrs_ai_tidy_answer(text, TRUE);
		g_autofree gchar *checked = lrs_research_check_citations(tidy, self->sources->len, NULL,
		                                                         &follow_up->dropped);

		g_string_assign(follow_up->answer, checked);
	}
	emit_changed(self);
	g_task_return_boolean(task, TRUE);
}

/**
 * lrs_research_run_ask_async:
 * @self: a finished run (%LRS_RESEARCH_PHASE_DONE)
 * @question: the follow-up question, up to LRS_RESEARCH_MAX_FOLLOW_UP bytes
 * @cancellable: (nullable): a #GCancellable
 * @callback: called when the answer is complete or failed
 * @user_data: data for @callback
 *
 * Asks a follow-up question about the answer. The model gets the whole
 * conversation: the numbered sources with their text (the writing
 * prompt), the answer, earlier follow-ups, then @question, under the same
 * instructions, so it answers from the same pages and cites them the
 * same way; its answer gets the same citation check. No new search runs.
 * One follow-up at a time; it streams into the run's follow-ups and emits
 * "changed".
 */
void
lrs_research_run_ask_async(
	LrsResearchRun       *self,
	const gchar          *question,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	g_autoptr(GTask) task = NULL;
	g_autofree gchar *trimmed = NULL;
	LrsResearchFollowUp *follow_up;
	GList *messages = NULL;
	guint i;

	g_return_if_fail(LRS_IS_RESEARCH_RUN(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lrs_research_run_ask_async);
	trimmed = question != NULL ? g_strstrip(g_strdup(question)) : NULL;
	if (self->phase != LRS_RESEARCH_PHASE_DONE || self->prompt == NULL) {
		g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT,
		                        "follow-up questions wait for the answer");
		return;
	}
	if (self->answering) {
		g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_BLOCKED, "wait for the current follow-up answer");
		return;
	}
	if (trimmed == NULL || trimmed[0] == '\0' || strlen(trimmed) > LRS_RESEARCH_MAX_FOLLOW_UP) {
		g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT,
		                        "a follow-up question has 1 to %d characters", LRS_RESEARCH_MAX_FOLLOW_UP);
		return;
	}

	/* the conversation so far: sources and answer, earlier follow-ups */
	messages = g_list_append(messages, ai_message_new_user(self->prompt));
	messages = g_list_append(messages, ai_message_new_assistant(self->answer->str));
	for (i = 0; i < self->follow_ups->len; i++) {
		LrsResearchFollowUp *earlier = g_ptr_array_index(self->follow_ups, i);

		if (earlier->error != NULL)
			continue;
		messages = g_list_append(messages, ai_message_new_user(earlier->question));
		messages = g_list_append(messages, ai_message_new_assistant(earlier->answer->str));
	}
	messages = g_list_append(messages, ai_message_new_user(trimmed));

	follow_up = g_new0(LrsResearchFollowUp, 1);
	follow_up->question = g_steal_pointer(&trimmed);
	follow_up->answer = g_string_new(NULL);
	g_ptr_array_add(self->follow_ups, follow_up);
	self->answering = TRUE;
	emit_changed(self);
	lrs_ai_answer_async(self->provider, messages, writing_system_prompt(self), self->options.max_tokens,
	                    self->options.timeout, on_follow_up_delta, self, cancellable, on_follow_up_written,
	                    g_steal_pointer(&task));
	g_list_free_full(messages, g_object_unref);
}

/**
 * lrs_research_run_ask_finish:
 * @self: the run
 * @result: the result given to the callback
 * @error: return location for a #GError
 *
 * Returns: %TRUE when the follow-up answer is complete
 */
gboolean
lrs_research_run_ask_finish(
	LrsResearchRun  *self,
	GAsyncResult    *result,
	GError         **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/**
 * lrs_research_run_get_follow_ups:
 * @self: a run
 *
 * Returns: (transfer none) (element-type LrsResearchFollowUp): the
 *   follow-up questions and their answers, in order
 */
GPtrArray *
lrs_research_run_get_follow_ups(
	LrsResearchRun  *self
){
	g_return_val_if_fail(LRS_IS_RESEARCH_RUN(self), NULL);
	return self->follow_ups;
}

/**
 * lrs_research_run_is_answering:
 * @self: a run
 *
 * Returns: whether a follow-up answer is being written
 */
gboolean
lrs_research_run_is_answering(
	LrsResearchRun  *self
){
	g_return_val_if_fail(LRS_IS_RESEARCH_RUN(self), FALSE);
	return self->answering;
}

/* ------------------------------------------------------------------------ */
/* GObject                                                                  */
/* ------------------------------------------------------------------------ */

static void
lrs_research_run_dispose(GObject *object)
{
	LrsResearchRun *self = LRS_RESEARCH_RUN(object);

	g_clear_object(&self->index);
	G_OBJECT_CLASS(lrs_research_run_parent_class)->dispose(object);
}

static void
lrs_research_run_finalize(GObject *object)
{
	LrsResearchRun *self = LRS_RESEARCH_RUN(object);

	g_clear_object(&self->context);
	g_clear_object(&self->provider);
	g_free(self->question);
	g_clear_pointer(&self->base, lrs_query_unref);
	g_clear_object(&self->lens);
	g_free(self->system_prompt);
	g_ptr_array_unref(self->pool);
	g_ptr_array_unref(self->sources);
	g_ptr_array_unref(self->queries);
	g_clear_pointer(&self->follow_up_responses, g_ptr_array_unref);
	g_hash_table_unref(self->taken);
	g_hash_table_unref(self->per_host);
	g_string_free(self->answer, TRUE);
	g_free(self->prompt);
	g_ptr_array_unref(self->follow_ups);
	g_clear_error(&self->error);
	g_clear_object(&self->task);
	g_clear_object(&self->cancellable);
	G_OBJECT_CLASS(lrs_research_run_parent_class)->finalize(object);
}

static void
lrs_research_run_get_property(
	GObject     *object,
	guint        prop_id,
	GValue      *value,
	GParamSpec  *pspec
){
	LrsResearchRun *self = LRS_RESEARCH_RUN(object);

	switch (prop_id) {
	case PROP_PHASE:
		g_value_set_int(value, (gint)self->phase);
		break;
	case PROP_DONE:
		g_value_set_uint(value, self->done);
		break;
	case PROP_TOTAL:
		g_value_set_uint(value, self->total);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lrs_research_run_class_init(LrsResearchRunClass *klass)
{
	G_OBJECT_CLASS(klass)->dispose = lrs_research_run_dispose;
	G_OBJECT_CLASS(klass)->finalize = lrs_research_run_finalize;
	G_OBJECT_CLASS(klass)->get_property = lrs_research_run_get_property;

	/**
	 * LrsResearchRun:phase:
	 *
	 * Where the run is, an #LrsResearchPhase as an int, for hosts that do
	 * not link the module (the CLI).
	 */
	props[PROP_PHASE] = g_param_spec_int("phase", NULL, NULL, 0, LRS_RESEARCH_PHASE_FAILED, 0,
	                                     G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LrsResearchRun:done:
	 *
	 * Steps done in this phase (lrs_research_run_get_progress()).
	 */
	props[PROP_DONE] = g_param_spec_uint("done", NULL, NULL, 0, G_MAXUINT, 0,
	                                     G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LrsResearchRun:total:
	 *
	 * Steps in this phase; 0 when it has none to count.
	 */
	props[PROP_TOTAL] = g_param_spec_uint("total", NULL, NULL, 0, G_MAXUINT, 0,
	                                      G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(G_OBJECT_CLASS(klass), N_PROPS, props);

	/**
	 * LrsResearchRun::changed:
	 * @self: the run
	 *
	 * The phase, the progress or the answer moved.
	 */
	signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                       NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
lrs_research_run_init(LrsResearchRun *self)
{
	self->pool = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_result_unref);
	self->sources = g_ptr_array_new_with_free_func(source_free);
	self->queries = g_ptr_array_new_with_free_func(g_free);
	self->taken = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	self->per_host = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	self->answer = g_string_new(NULL);
	self->follow_ups = g_ptr_array_new_with_free_func(follow_up_free);
}

/**
 * lrs_research_run_new:
 * @context: the context whose engines search and whose fetcher reads
 * @provider: a provider from lrs_ai_setup_new_provider()
 * @question: the question, up to LRS_RESEARCH_MAX_QUESTION bytes
 * @base: (nullable): the defaults of every search (engines, category,
 *   language)
 * @lens: (nullable): the lens the searches use
 * @options: how the run works; copied
 *
 * A run, not yet started. When the index module is loaded and active,
 * the run reads fresh pages from it.
 *
 * Returns: (transfer full): the run
 */
LrsResearchRun *
lrs_research_run_new(
	LrsContext                *context,
	GObject                   *provider,
	const gchar               *question,
	LrsQuery                  *base,
	LrsLens                   *lens,
	const LrsResearchOptions  *options
){
	LrsResearchRun *self;
	LrsModule *index;

	g_return_val_if_fail(LRS_IS_CONTEXT(context), NULL);
	g_return_val_if_fail(G_IS_OBJECT(provider), NULL);
	g_return_val_if_fail(question != NULL, NULL);
	g_return_val_if_fail(options != NULL, NULL);

	self = g_object_new(LRS_TYPE_RESEARCH_RUN, NULL);
	self->context = g_object_ref(context);
	self->provider = g_object_ref(provider);
	self->question = g_strstrip(g_strdup(question));
	self->base = base != NULL ? lrs_query_ref(base) : NULL;
	self->lens = lens != NULL ? g_object_ref(lens) : NULL;
	self->options = *options;
	self->options.pages = CLAMP(options->pages, 1, LRS_RESEARCH_MAX_PAGES);
	self->options.concurrency = MAX(options->concurrency, 1);
	self->system_prompt = g_strdup(options->system_prompt);
	self->options.system_prompt = NULL;
	g_ptr_array_add(self->queries, g_strdup(self->question));

	index = lrs_module_manager_find(lrs_context_get_modules(context), "index");
	if (index != NULL && lrs_module_is_active(index) && options->cache_max_age >= 0)
		self->index = g_object_ref(index);
	return self;
}

/**
 * lrs_research_run_start:
 * @self: a run not yet started
 * @cancellable: (nullable): cancels the whole run
 * @callback: called when the run is done or has failed
 * @user_data: data for @callback
 *
 * Starts the run. Its state can be read at any time, and "changed" says
 * when it moves.
 */
void
lrs_research_run_start(
	LrsResearchRun       *self,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	g_autoptr(LrsQuery) query = NULL;
	g_autoptr(LrsSearchService) service = NULL;

	g_return_if_fail(LRS_IS_RESEARCH_RUN(self));
	g_return_if_fail(self->phase == LRS_RESEARCH_PHASE_PENDING);

	self->task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(self->task, lrs_research_run_start);
	self->cancellable = cancellable != NULL ? g_object_ref(cancellable) : g_cancellable_new();
	self->started = g_get_monotonic_time();

	if (self->question[0] == '\0' || strlen(self->question) > LRS_RESEARCH_MAX_QUESTION) {
		fail(self, g_error_new(LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT,
		                       "a research question has 1 to %d characters", LRS_RESEARCH_MAX_QUESTION));
		return;
	}
	set_phase(self, LRS_RESEARCH_PHASE_SEARCHING, 0);
	query = make_query(self, self->question);
	service = lrs_search_service_new(self->context);
	lrs_search_service_search_async(service, query, self->lens, self->cancellable, on_searched, g_object_ref(self));
}

/**
 * lrs_research_run_finish:
 * @self: the run
 * @result: the result given to the callback
 * @error: return location for a #GError
 *
 * Returns: %TRUE when the answer is complete
 */
gboolean
lrs_research_run_finish(
	LrsResearchRun  *self,
	GAsyncResult    *result,
	GError         **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/* ------------------------------------------------------------------------ */
/* Reading a run                                                            */
/* ------------------------------------------------------------------------ */

/**
 * lrs_research_run_get_question:
 * @self: a run
 *
 * Returns: (transfer none): the question, trimmed
 */
const gchar *
lrs_research_run_get_question(
	LrsResearchRun  *self
){
	g_return_val_if_fail(LRS_IS_RESEARCH_RUN(self), NULL);
	return self->question;
}

/**
 * lrs_research_run_get_phase:
 * @self: a run
 *
 * Returns: where the run is
 */
LrsResearchPhase
lrs_research_run_get_phase(
	LrsResearchRun  *self
){
	g_return_val_if_fail(LRS_IS_RESEARCH_RUN(self), LRS_RESEARCH_PHASE_FAILED);
	return self->phase;
}

/**
 * lrs_research_run_get_progress:
 * @self: a run
 * @done: (out) (optional): steps done in this phase
 * @total: (out) (optional): steps in this phase; 0 when it has none to
 *   count (searching, writing)
 *
 * Progress within the phase: pages read of the pages chosen, follow-up
 * searches answered of those planned.
 */
void
lrs_research_run_get_progress(
	LrsResearchRun  *self,
	guint           *done,
	guint           *total
){
	g_return_if_fail(LRS_IS_RESEARCH_RUN(self));
	if (done != NULL)
		*done = self->done;
	if (total != NULL)
		*total = self->total;
}

/**
 * lrs_research_run_get_answer:
 * @self: a run
 *
 * Returns: (transfer none): the answer in Markdown: what has streamed in
 *   while writing, the checked answer once done, "" before
 */
const gchar *
lrs_research_run_get_answer(
	LrsResearchRun  *self
){
	g_return_val_if_fail(LRS_IS_RESEARCH_RUN(self), NULL);
	return self->answer->str;
}

/**
 * lrs_research_run_get_sources:
 * @self: a run
 *
 * Returns: (transfer none) (element-type LrsResearchSource): the numbered
 *   sources, once chosen
 */
GPtrArray *
lrs_research_run_get_sources(
	LrsResearchRun  *self
){
	g_return_val_if_fail(LRS_IS_RESEARCH_RUN(self), NULL);
	return self->sources;
}

/**
 * lrs_research_run_get_cited_results:
 * @self: a run
 *
 * Returns: (transfer container) (element-type LrsResult): the sources'
 *   results in citation order, for renderers that link "[n]"
 */
GPtrArray *
lrs_research_run_get_cited_results(
	LrsResearchRun  *self
){
	GPtrArray *out = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_result_unref);
	guint i;

	g_return_val_if_fail(LRS_IS_RESEARCH_RUN(self), out);
	for (i = 0; i < self->sources->len; i++)
		g_ptr_array_add(out, lrs_result_ref(((LrsResearchSource *)g_ptr_array_index(self->sources, i))->result));
	return out;
}

/**
 * lrs_research_run_get_queries:
 * @self: a run
 *
 * Returns: (transfer none) (element-type utf8): the searches run: the
 *   question, then a deep run's follow-ups
 */
GPtrArray *
lrs_research_run_get_queries(
	LrsResearchRun  *self
){
	g_return_val_if_fail(LRS_IS_RESEARCH_RUN(self), NULL);
	return self->queries;
}

/**
 * lrs_research_run_get_dropped_citations:
 * @self: a run
 *
 * Returns: citations the check removed because no such source exists
 */
guint
lrs_research_run_get_dropped_citations(
	LrsResearchRun  *self
){
	g_return_val_if_fail(LRS_IS_RESEARCH_RUN(self), 0);
	return self->dropped;
}

/**
 * lrs_research_run_get_error:
 * @self: a run
 *
 * Returns: (transfer none) (nullable): why the run failed
 */
const GError *
lrs_research_run_get_error(
	LrsResearchRun  *self
){
	g_return_val_if_fail(LRS_IS_RESEARCH_RUN(self), NULL);
	return self->error;
}

/**
 * lrs_research_run_get_elapsed_ms:
 * @self: a run
 *
 * Returns: milliseconds since the start, or the run's length once over
 */
gint64
lrs_research_run_get_elapsed_ms(
	LrsResearchRun  *self
){
	g_return_val_if_fail(LRS_IS_RESEARCH_RUN(self), 0);
	if (self->started == 0)
		return 0;
	return ((self->finished != 0 ? self->finished : g_get_monotonic_time()) - self->started) / 1000;
}

/**
 * lrs_research_run_is_deep:
 * @self: a run
 *
 * Returns: whether the run plans follow-up searches
 */
gboolean
lrs_research_run_is_deep(
	LrsResearchRun  *self
){
	g_return_val_if_fail(LRS_IS_RESEARCH_RUN(self), FALSE);
	return self->options.deep;
}
