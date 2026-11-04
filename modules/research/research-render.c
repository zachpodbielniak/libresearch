/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* research-render.c - a research run as LQL rows and as HTML */

#include "research-render.h"
#include "ai-render.h"

#include <string.h>

/*
 * The LQL table of a run (the "research" command's rows) is one answer
 * row followed by one row per numbered source. Every row has every
 * column; what does not apply is NULL:
 *
 *   kind               "answer" or "source"
 *   n                  the source's citation number          (source)
 *   title              the question / the page's title
 *   url, host          the page                               (source)
 *   text               the answer, Markdown with [n]           (answer)
 *   excerpt            the start of the text read, or snippet (source)
 *   read               the page's text was read               (source)
 *   from_index         ...from the personal index             (source)
 *   archive_url        ...from this Wayback Machine copy      (source)
 *   cited              the answer cites it                    (source)
 *   query              the search that found it               (source)
 *   engines            the engines that returned it           (source)
 *   model              provider and model                     (answer)
 *   elapsed_ms         how long the run took                  (answer)
 *   deep               a deep run                             (answer)
 *   queries            every search run                       (answer)
 *   dropped_citations  citations removed by the check         (answer)
 *
 * After the sources come the follow-ups asked on the web page, one row
 * each: kind "followup", the question in title, the answer in text.
 *
 * The core reads this shape back (lrs-lql-research.c) for the CLI's and
 * the API's formats and for feeds, so the names are a contract.
 */

/* characters of a source's text kept as its excerpt */
#define EXCERPT_CHARS (280)

static const struct
{
	const gchar   *name;
	LqlValueType   type;
	const gchar   *description;
} columns[] = {
	{ "kind", LQL_VALUE_TYPE_STRING, "\"answer\" (the first row), \"source\" or \"followup\"" },
	{ "n", LQL_VALUE_TYPE_INT, "a source's citation number, from 1" },
	{ "title", LQL_VALUE_TYPE_STRING, "the question (answer), the page's title (source)" },
	{ "url", LQL_VALUE_TYPE_STRING, "the source's address" },
	{ "host", LQL_VALUE_TYPE_STRING, "the source's host, lower case" },
	{ "text", LQL_VALUE_TYPE_STRING, "the answer in Markdown, citing sources as [n]" },
	{ "excerpt", LQL_VALUE_TYPE_STRING, "the start of the text read, or the snippet" },
	{ "read", LQL_VALUE_TYPE_BOOLEAN, "the page's text was read (FALSE: snippet only)" },
	{ "from_index", LQL_VALUE_TYPE_BOOLEAN, "the text came from the personal index" },
	{ "archive_url", LQL_VALUE_TYPE_STRING, "the Wayback Machine copy read when the page was gone" },
	{ "cited", LQL_VALUE_TYPE_BOOLEAN, "the answer cites the source" },
	{ "query", LQL_VALUE_TYPE_STRING, "the search that found the source" },
	{ "engines", LQL_VALUE_TYPE_ARRAY, "the engines that returned the source" },
	{ "model", LQL_VALUE_TYPE_STRING, "the provider and model that wrote the answer" },
	{ "elapsed_ms", LQL_VALUE_TYPE_INT, "how long the run took" },
	{ "deep", LQL_VALUE_TYPE_BOOLEAN, "whether follow-up searches ran" },
	{ "queries", LQL_VALUE_TYPE_ARRAY, "every search the run made, the question first" },
	{ "dropped_citations", LQL_VALUE_TYPE_INT, "citations of sources that do not exist, removed" },
};

/**
 * lrs_research_columns:
 *
 * Returns: (transfer container) (element-type LqlColumn): the columns of
 *   the "research" command, for help and completion
 */
GPtrArray *
lrs_research_columns(void)
{
	GPtrArray *out = g_ptr_array_new_with_free_func((GDestroyNotify)lql_column_unref);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(columns); i++)
		g_ptr_array_add(out, lql_column_new(columns[i].name, columns[i].type, columns[i].description));
	return out;
}

static LqlValue *
string_or_null(
	const gchar  *text
){
	return text != NULL ? lql_value_new_string(text) : lql_value_new_null();
}

/* A row with every column NULL, its kind set. */
static LqlRecord *
empty_row(
	const gchar  *kind
){
	LqlRecord *row = lql_record_new();
	guint i;

	for (i = 0; i < G_N_ELEMENTS(columns); i++)
		lql_record_take(row, columns[i].name, lql_value_new_null());
	lql_record_take(row, "kind", lql_value_new_string(kind));
	return row;
}

/**
 * lrs_research_run_to_table:
 * @run: a finished run
 * @model: (nullable): the provider and model, for the answer row
 *
 * Returns: (transfer full): the run as the "research" command's table
 */
LqlTable *
lrs_research_run_to_table(
	LrsResearchRun  *run,
	const gchar     *model
){
	LqlTable *table = lql_table_new();
	GPtrArray *sources = lrs_research_run_get_sources(run);
	GPtrArray *queries = lrs_research_run_get_queries(run);
	g_autoptr(GPtrArray) query_values = g_ptr_array_new_with_free_func((GDestroyNotify)lql_value_unref);
	LqlRecord *answer;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(columns); i++)
		lql_table_add_column(table, columns[i].name, columns[i].type);

	/* the answer first */
	answer = empty_row("answer");
	for (i = 0; i < queries->len; i++)
		g_ptr_array_add(query_values, lql_value_new_string(g_ptr_array_index(queries, i)));
	lql_record_take(answer, "title", lql_value_new_string(lrs_research_run_get_question(run)));
	lql_record_take(answer, "text", lql_value_new_string(lrs_research_run_get_answer(run)));
	lql_record_take(answer, "model", string_or_null(model));
	lql_record_take(answer, "elapsed_ms", lql_value_new_int(lrs_research_run_get_elapsed_ms(run)));
	lql_record_take(answer, "deep", lql_value_new_boolean(lrs_research_run_is_deep(run)));
	lql_record_take(answer, "queries", lql_value_new_array(query_values));
	lql_record_take(answer, "dropped_citations", lql_value_new_int(lrs_research_run_get_dropped_citations(run)));
	lql_table_take_row(table, answer);

	/* then each source, in citation order */
	for (i = 0; i < sources->len; i++) {
		LrsResearchSource *source = g_ptr_array_index(sources, i);
		LrsResult *r = source->result;
		LqlRecord *row = empty_row("source");
		g_autoptr(GPtrArray) engines = g_ptr_array_new_with_free_func((GDestroyNotify)lql_value_unref);
		g_autofree gchar *host = lrs_url_get_host(r->url);
		g_autofree gchar *excerpt = lrs_text_truncate(source->text != NULL ? source->text :
		                                              r->snippet != NULL ? r->snippet : "", EXCERPT_CHARS);
		guint e;

		for (e = 0; r->engines != NULL && e < r->engines->len; e++)
			g_ptr_array_add(engines, lql_value_new_string(g_ptr_array_index(r->engines, e)));
		lql_record_take(row, "n", lql_value_new_int(source->n));
		lql_record_take(row, "title", string_or_null(r->title != NULL && r->title[0] != '\0' ? r->title : r->url));
		lql_record_take(row, "url", lql_value_new_string(r->url));
		if (host != NULL) {
			g_autofree gchar *lower = g_ascii_strdown(host, -1);

			lql_record_take(row, "host", lql_value_new_string(lower));
		}
		lql_record_take(row, "excerpt", excerpt[0] != '\0' ? lql_value_new_string(excerpt) : lql_value_new_null());
		lql_record_take(row, "read", lql_value_new_boolean(source->text != NULL));
		lql_record_take(row, "from_index", lql_value_new_boolean(source->from_index));
		lql_record_take(row, "archive_url", string_or_null(source->archive_url));
		lql_record_take(row, "cited", lql_value_new_boolean(source->cited));
		lql_record_take(row, "query", string_or_null(source->query));
		lql_record_take(row, "engines", lql_value_new_array(engines));
		lql_table_take_row(table, row);
	}

	/* then the follow-ups that were answered */
	for (i = 0; i < lrs_research_run_get_follow_ups(run)->len; i++) {
		LrsResearchFollowUp *follow_up = g_ptr_array_index(lrs_research_run_get_follow_ups(run), i);
		LqlRecord *row;

		if (!follow_up->done || follow_up->error != NULL)
			continue;
		row = empty_row("followup");
		lql_record_take(row, "title", lql_value_new_string(follow_up->question));
		lql_record_take(row, "text", lql_value_new_string(follow_up->answer->str));
		lql_record_take(row, "dropped_citations", lql_value_new_int(follow_up->dropped));
		lql_table_take_row(table, row);
	}
	return table;
}

/* ------------------------------------------------------------------------ */
/* HTML                                                                     */
/* ------------------------------------------------------------------------ */

/* What the run is doing, for people. */
static gchar *
progress_text(
	LrsResearchRun  *run
){
	guint done = 0;
	guint total = 0;

	lrs_research_run_get_progress(run, &done, &total);
	switch (lrs_research_run_get_phase(run)) {
	case LRS_RESEARCH_PHASE_PENDING:
	case LRS_RESEARCH_PHASE_SEARCHING:
		return g_strdup("Searching\xe2\x80\xa6");
	case LRS_RESEARCH_PHASE_PLANNING:
		return total > 0 ? g_strdup_printf("Running follow-up searches: %u of %u\xe2\x80\xa6", done, total)
		                 : g_strdup("Planning follow-up searches\xe2\x80\xa6");
	case LRS_RESEARCH_PHASE_READING:
		return g_strdup_printf("Reading pages: %u of %u\xe2\x80\xa6", done, total);
	case LRS_RESEARCH_PHASE_WRITING:
		return g_strdup("Writing the answer\xe2\x80\xa6");
	case LRS_RESEARCH_PHASE_DONE:
	case LRS_RESEARCH_PHASE_FAILED:
	default:
		return NULL;
	}
}

/**
 * lrs_research_render_body:
 * @run: a run, in any phase
 * @id: the run's id, for the poll and the downloads
 * @mount_url: the module's mount ("/x/research")
 * @model: (nullable): the provider and model, shown when done
 * @max_turns: follow-up questions allowed; the form disappears after
 *
 * The run's fragment on the /research page: the progress (polling itself
 * every 900 ms while the run works or a follow-up is being answered), the
 * answer with its citations linked, the sources with read / snippet / not
 * cited marks, the follow-up questions and their answers, the question
 * form, and the downloads. Everything from the run is escaped.
 *
 * Returns: (transfer full): the HTML
 */
gchar *
lrs_research_render_body(
	LrsResearchRun  *run,
	const gchar     *id,
	const gchar     *mount_url,
	const gchar     *model,
	guint            max_turns
){
	GString *out = g_string_new(NULL);
	LrsResearchPhase phase = lrs_research_run_get_phase(run);
	gboolean working = phase != LRS_RESEARCH_PHASE_DONE && phase != LRS_RESEARCH_PHASE_FAILED;
	gboolean answering = lrs_research_run_is_answering(run);
	GPtrArray *follow_ups = lrs_research_run_get_follow_ups(run);
	GPtrArray *sources = lrs_research_run_get_sources(run);
	GPtrArray *queries = lrs_research_run_get_queries(run);
	g_autoptr(GPtrArray) cited = lrs_research_run_get_cited_results(run);
	g_autofree gchar *progress = progress_text(run);
	g_autofree gchar *question = lrs_text_escape_html(lrs_research_run_get_question(run));
	guint i;

	g_string_append_printf(out, "<div class=\"research-run\" id=\"research-%s\"", id);
	if (working || answering)
		g_string_append_printf(out, " hx-get=\"%s/poll?r=%s\" hx-trigger=\"load delay:900ms\" hx-swap=\"outerHTML\"",
		                       mount_url, id);
	g_string_append_printf(out, " aria-live=\"polite\" aria-busy=\"%s\"><h2 class=\"research-q\">%s</h2>",
	                       working ? "true" : "false", question);

	if (progress != NULL)
		g_string_append_printf(out, "<p class=\"research-progress\">%s<span class=\"ai-dots\"></span></p>", progress);

	/* the follow-up searches of a deep run */
	if (queries->len > 1) {
		g_string_append(out, "<p class=\"research-queries\">Also searched: ");
		for (i = 1; i < queries->len; i++) {
			g_autofree gchar *q = lrs_text_escape_html(g_ptr_array_index(queries, i));

			g_string_append_printf(out, "%s<q>%s</q>", i > 1 ? ", " : "", q);
		}
		g_string_append(out, "</p>");
	}

	if (phase == LRS_RESEARCH_PHASE_FAILED) {
		const GError *error = lrs_research_run_get_error(run);
		g_autofree gchar *message = lrs_text_escape_html(error != NULL ? error->message : "failed");

		g_string_append_printf(out, "<div class=\"notice error\">Research failed: %s</div>", message);
	}

	/* the answer, streamed while writing */
	if (lrs_research_run_get_answer(run)[0] != '\0') {
		g_autofree gchar *html = lrs_ai_markdown_to_html(lrs_research_run_get_answer(run), cited);

		g_string_append_printf(out, "<article class=\"research-answer ai-turn%s\">%s</article>",
		                       working ? " ai-pending" : "", html);
	}

	/* the sources, once chosen */
	if (sources->len > 0 && phase != LRS_RESEARCH_PHASE_SEARCHING) {
		g_string_append(out, "<h3>Sources</h3><ol class=\"research-sources ai-sources\">");
		for (i = 0; i < sources->len; i++) {
			LrsResearchSource *source = g_ptr_array_index(sources, i);
			g_autofree gchar *href = lrs_text_escape_html(source->result->url);
			g_autofree gchar *title = lrs_text_escape_html(source->result->title != NULL &&
			                                               source->result->title[0] != '\0' ?
			                                               source->result->title : source->result->url);
			g_autofree gchar *host = lrs_url_get_host(source->result->url);
			g_autofree gchar *host_html = lrs_text_escape_html(host != NULL ? host : "");
			g_autofree gchar *archive = NULL;
			const gchar *mark;
			const gchar *mark_class;

			if (phase == LRS_RESEARCH_PHASE_READING && source->text == NULL) {
				mark = "";
				mark_class = "ai-unread";
			} else if (source->text == NULL) {
				mark = "snippet only";
				mark_class = "ai-unread";
			} else {
				mark = source->from_index ? "read (personal index)" :
				       source->archive_url != NULL ? "read (Wayback copy)" : "page read";
				mark_class = "ai-read";
			}
			/* the Wayback copy the text came from, linked (http(s) only) */
			if (source->archive_url != NULL && lrs_url_is_http(source->archive_url)) {
				g_autofree gchar *archive_href = lrs_text_escape_html(source->archive_url);

				archive = g_strdup_printf(" <small><a class=\"research-archive\" href=\"%s\" rel=\"noreferrer\">"
				                          "archived copy</a></small>", archive_href);
			}
			g_string_append_printf(out, "<li id=\"src-%s-%u\"><a href=\"%s\" rel=\"noreferrer\">%s</a> "
			                       "<small class=\"research-host\">%s</small><small class=\"%s\">%s</small>%s%s</li>",
			                       id, source->n, href, title, host_html, mark_class, mark,
			                       archive != NULL ? archive : "",
			                       phase == LRS_RESEARCH_PHASE_DONE && !source->cited ?
			                       "<small class=\"research-uncited\">not cited</small>" : "");
		}
		g_string_append(out, "</ol>");
	}

	/* when done: who wrote it, the check, the downloads */
	if (phase == LRS_RESEARCH_PHASE_DONE) {
		g_autofree gchar *model_html = lrs_text_escape_html(model != NULL ? model : "");
		guint dropped = lrs_research_run_get_dropped_citations(run);

		g_string_append_printf(out, "<p class=\"research-meta\"><span>%s</span><span>%.1f s</span>",
		                       model_html, (gdouble)lrs_research_run_get_elapsed_ms(run) / 1000.0);
		if (dropped > 0)
			g_string_append_printf(out, "<span title=\"citations of sources that do not exist\">%u citation%s "
			                       "removed</span>", dropped, dropped == 1 ? "" : "s");
		g_string_append_printf(out, "<a href=\"%s/export?r=%s&amp;format=org\" download=\"research.org\">org</a>"
		                       "<a href=\"%s/export?r=%s&amp;format=markdown\" download=\"research.md\">Markdown</a>"
		                       "<a href=\"%s/export?r=%s&amp;format=json\">JSON</a></p>",
		                       mount_url, id, mount_url, id, mount_url, id);
		g_string_append(out, "<p class=\"research-note\">AI-generated from the pages listed; check the cited "
		                     "sources.</p>");

		/* the follow-up conversation, then the form for the next question */
		for (i = 0; i < follow_ups->len; i++) {
			LrsResearchFollowUp *follow_up = g_ptr_array_index(follow_ups, i);
			g_autofree gchar *q = lrs_text_escape_html(follow_up->question);

			g_string_append_printf(out, "<div class=\"ai-turn ai-user research-followup-q\">%s</div>", q);
			if (follow_up->error != NULL) {
				g_autofree gchar *e = lrs_text_escape_html(follow_up->error);

				g_string_append_printf(out, "<div class=\"ai-turn ai-error\">%s</div>", e);
			} else {
				g_autofree gchar *html = lrs_ai_markdown_to_html(follow_up->answer->str, cited);

				g_string_append_printf(out, "<div class=\"ai-turn research-followup-a%s\">%s%s</div>",
				                       follow_up->done ? "" : " ai-pending", html,
				                       follow_up->done ? "" : "<span class=\"ai-dots\"></span>");
			}
		}
		if (!answering && follow_ups->len < max_turns)
			g_string_append_printf(out,
				"<form class=\"research-ask ai-ask\" hx-post=\"%s/ask\" hx-target=\"#research-%s\" "
				"hx-swap=\"outerHTML\"><input type=\"hidden\" name=\"r\" value=\"%s\">"
				"<input type=\"text\" name=\"message\" maxlength=\"2000\" required autocomplete=\"off\" "
				"placeholder=\"Ask a follow-up about these sources\xe2\x80\xa6\" aria-label=\"Ask a follow-up question\">"
				"<button type=\"submit\">Ask</button></form>", mount_url, id, id);
		else if (!answering)
			g_string_append(out, "<p class=\"research-note\">This answer has reached its follow-up limit.</p>");
	}
	g_string_append(out, "</div>");
	return g_string_free(out, FALSE);
}

/**
 * lrs_research_css:
 *
 * Returns: (transfer none): the /research page's styles (the answer
 *   reuses the ai module's .ai-turn, .ai-cite and .ai-sources look, which
 *   is repeated here so research works without the ai module)
 */
const gchar *
lrs_research_css(void)
{
	return
		".research-form { display: flex; flex-direction: column; gap: 0.6rem; margin-bottom: 1.2rem; }\n"
		".research-form textarea { min-height: 4.5rem; padding: 0.7rem 0.9rem; font: inherit; color: var(--text);"
		" background: var(--surface0); border: 1px solid var(--surface1); border-radius: 0.8rem; resize: vertical; }\n"
		".research-form textarea:focus { outline: none; border-color: var(--accent);"
		" box-shadow: 0 0 0 3px var(--accent-soft); }\n"
		".research-form .research-row { display: flex; align-items: center; gap: 1rem; flex-wrap: wrap; }\n"
		".research-form button { padding: 0.55rem 1.4rem; font: inherit; font-weight: 600; cursor: pointer;"
		" color: var(--crust); background: var(--accent); border: 0; border-radius: 999px; }\n"
		".research-run { padding: 1rem 1.1rem; border: 1px solid var(--accent-line); border-radius: 1rem;"
		" background: var(--mantle); }\n"
		".research-q { margin: 0 0 0.6rem; font-size: 1.1rem; }\n"
		".research-progress, .research-queries, .research-note { color: var(--subtext0); font-size: 0.9rem; }\n"
		".research-meta { display: flex; flex-wrap: wrap; gap: 0.9rem; font-size: 0.8rem; color: var(--overlay1); }\n"
		".research-host { margin-left: 0.4rem; color: var(--overlay1); }\n"
		".research-uncited { margin-left: 0.4rem; color: var(--overlay0); font-style: italic; }\n"
		".research-panel a { display: block; padding: 0.5rem 1rem; text-align: center; font-weight: 600;"
		" color: var(--accent); border: 1px solid var(--accent-line); border-radius: 999px; }\n"
		".research-run .ai-turn { font-size: 0.95rem; line-height: 1.65; color: var(--subtext1); }\n"
		".research-run .ai-turn h4 { margin: 0.8rem 0 0.3rem; color: var(--text); }\n"
		".research-run a.ai-cite { display: inline-block; min-width: 1.15rem; margin: 0 0.1rem; padding: 0 0.3rem;"
		" border-radius: 999px; font-size: 0.7rem; font-weight: 700; line-height: 1.35; text-align: center;"
		" vertical-align: 0.15em; color: var(--crust); background: var(--accent); text-decoration: none; }\n"
		".research-sources { padding-left: 1.4rem; font-size: 0.88rem; }\n"
		".research-sources li { margin: 0.2rem 0; }\n"
		".research-sources small { margin-left: 0.4rem; font-size: 0.72rem; }\n"
		".research-sources .ai-read { color: var(--green); }\n"
		".research-sources .ai-unread { color: var(--overlay1); }\n"
		".research-run .ai-user { margin: 0.8rem 0 0.4rem 2rem; padding: 0.45rem 0.75rem; color: var(--text);"
		" border-radius: 0.8rem 0.8rem 0.2rem 0.8rem; background: var(--surface0); }\n"
		".research-run .ai-error { color: var(--red); }\n"
		".research-ask { display: flex; gap: 0.4rem; margin-top: 0.6rem; }\n"
		".research-ask input[type=\"text\"] { flex: 1; min-width: 0; padding: 0.45rem 0.8rem; font: inherit;"
		" color: var(--text); background: var(--surface0); border: 1px solid var(--surface1); border-radius: 999px; }\n"
		".research-ask button { padding: 0 0.9rem; font: inherit; font-weight: 600; cursor: pointer;"
		" color: var(--crust); background: var(--accent); border: 0; border-radius: 999px; }\n"
		".research-archive { color: var(--overlay1); }\n"
		".research-run .ai-dots::after { content: \"\\2026\"; animation: ai-pulse 1.2s ease-in-out infinite; }\n"
		"@keyframes ai-pulse { 50% { opacity: 0.25; } }\n";
}
