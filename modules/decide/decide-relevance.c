/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* decide-relevance.c - asking whether each result is about the query */

#include "decide-relevance.h"

#include <string.h>

/*
 * One decision request per search page. The state is plain text (every
 * backend, Laya included, accepts a string): the query, then each result
 * under an id r1, r2, ... The questions are one Noul per result, "is rN
 * relevant to the query?", with the false case described as the kinds
 * of junk metasearch returns: another meaning of a query word, an
 * unrelated product, SEO spam, a page sharing only a word. Questions in
 * one request cannot see each other, so each names its result.
 */

/* the longest snippet sent per result; keeps the state small */
#define SNIPPET_CHARS (300)

/**
 * lrs_decide_relevance_request:
 * @query: the query text
 * @category: the search category, e.g. "web"
 * @results: (element-type LrsResult): the results to judge, as r1..rN
 * @error: return location for an error
 *
 * Returns: (transfer full) (nullable): the request
 */
AiDecisionRequest *
lrs_decide_relevance_request(
	const gchar  *query,
	const gchar  *category,
	GPtrArray    *results,
	GError      **error
){
	g_autoptr(GString) state = g_string_new(NULL);
	g_autoptr(AiDecisionRequest) request = NULL;
	guint i;

	g_string_append_printf(state, "Search query: %s\nCategory: %s\n\nSearch results:\n", query, category);
	for (i = 0; i < results->len; i++) {
		LrsResult *r = g_ptr_array_index(results, i);
		g_autofree gchar *snippet = r->snippet != NULL ? lrs_text_truncate(r->snippet, SNIPPET_CHARS) : NULL;

		g_string_append_printf(state, "r%u: %s\n    %s\n", i + 1,
		                       r->title != NULL && r->title[0] != '\0' ? r->title : "(no title)", r->url);
		if (snippet != NULL && snippet[0] != '\0')
			g_string_append_printf(state, "    %s\n", snippet);
	}

	request = ai_decision_request_new(state->str);
	for (i = 0; i < results->len; i++) {
		g_autofree gchar *id = g_strdup_printf("r%u", i + 1);
		g_autofree gchar *question = g_strdup_printf(
			"Is search result %s relevant to what the search query is looking for?", id);
		g_autofree gchar *yes = g_strdup_printf("%s is about what the query is looking for", id);
		g_autofree gchar *no = g_strdup_printf(
			"%s is about something else: another meaning of a word in the query, an unrelated "
			"product or service, spam, or a page that only shares a word with the query", id);

		if (!ai_decision_request_add_noul(request, id, question, yes, no, error))
			return NULL;
	}
	return g_steal_pointer(&request);
}

/**
 * lrs_decide_relevance_apply:
 * @all: (element-type LrsResult): the search's results
 * @result: one judged result, in @all
 * @probability: the probability it is relevant, 0 to 1
 * @policy: what to do with the answer
 *
 * Records @probability as @result's relevance (for consumers such as
 * the ai module's deep research), then hides @result
 * (lrs_result_hide(), so the search can still disclose
 * it) when @probability is below the policy's threshold, recording the
 * probability as extra.relevance as the reason. Otherwise scales its
 * score by 0.25 + 0.75 * @probability (demote) and records
 * extra.relevance (annotate).
 *
 * Returns: %TRUE when @result was hidden
 */
gboolean
lrs_decide_relevance_apply(
	GPtrArray                 *all,
	LrsResult                 *result,
	gdouble                    probability,
	const LrsRelevancePolicy  *policy
){
	gchar text[G_ASCII_DTOSTR_BUF_SIZE];
	gboolean hide;

	(void)all;
	if (probability < 0.0 || probability > 1.0)
		return FALSE;
	result->relevance = probability;
	hide = probability < policy->drop_below;
	if (hide)
		lrs_result_hide(result, policy->hidden_by != NULL ? policy->hidden_by : "decide");
	else if (policy->demote)
		result->score *= 0.25 + 0.75 * probability;
	if (hide || policy->annotate) {
		/* locale independent, two decimals */
		g_ascii_formatd(text, sizeof text, "%.2f", probability);
		lrs_result_set_extra(result, "relevance", text);
	}
	return hide;
}
