/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* ai-render.c - safe HTML from model output, and the grounding prompt */

#include "ai-render.h"

#include <string.h>

/*
 * Model output is untrusted text. It is rendered from a small Markdown
 * subset into HTML that can never carry markup of its own: every line is
 * HTML-escaped first, and only then are the markers below (none of which
 * escaping changes) turned into tags.
 *   blocks:  paragraphs, "#".."###" headings, "-"/"*"/"1." lists,
 *            ``` fenced code
 *   inline:  **bold**, `code`, [n] citations of the numbered sources,
 *            [text](http(s) url) links
 * Links and citations open the source directly, with rel="noreferrer".
 */

/**
 * lrs_ai_default_system_prompt:
 *
 * The built-in instructions; modules.ai.system_prompt replaces them. A
 * function rather than an exported variable: test-ai links this file and
 * also loads ai.so, and two copies of a global would clash.
 *
 * Returns: (transfer none): the instructions
 */
const gchar *
lrs_ai_default_system_prompt(void)
{
	return
	"You are the research assistant of libresearch, a metasearch engine. You are given a "
	"search query, the numbered search results for it and, for some of them, an excerpt of "
	"the page text. Answer from that material only. Cite the results you use as [1], [2], "
	"and so on, right after the statement they support. If the results do not answer the "
	"question, say so plainly instead of guessing. Be concise: a short paragraph or a few "
	"bullet points, in Markdown. You have no tools; do not try to open files, run commands "
	"or browse.";
}

/* Appends @text (already escaped) with inline markers turned into tags. */
static void
append_inline(
	GString      *out,
	const gchar  *text,
	GPtrArray    *sources
){
	const gchar *p = text;

	while (*p != '\0') {
		/* **bold** */
		if (p[0] == '*' && p[1] == '*') {
			const gchar *end = strstr(p + 2, "**");

			if (end != NULL && end > p + 2) {
				g_string_append(out, "<strong>");
				g_string_append_len(out, p + 2, end - (p + 2));
				g_string_append(out, "</strong>");
				p = end + 2;
				continue;
			}
		}
		/* `code` */
		if (p[0] == '`') {
			const gchar *end = strchr(p + 1, '`');

			if (end != NULL && end > p + 1) {
				g_string_append(out, "<code>");
				g_string_append_len(out, p + 1, end - (p + 1));
				g_string_append(out, "</code>");
				p = end + 1;
				continue;
			}
		}
		if (p[0] == '[') {
			const gchar *close = strchr(p + 1, ']');

			/* [n]: a citation of source n */
			if (close != NULL && close - p > 1 && close - p <= 4) {
				gchar digits[4] = { 0 };
				guint64 n = 0;

				memcpy(digits, p + 1, (gsize)(close - p - 1));
				if (strspn(digits, "0123456789") == strlen(digits)) {
					n = g_ascii_strtoull(digits, NULL, 10);
					if (sources != NULL && n >= 1 && n <= sources->len) {
						LrsResult *r = g_ptr_array_index(sources, n - 1);
						g_autofree gchar *href = lrs_text_escape_html(r->url);
						g_autofree gchar *title = lrs_text_escape_html(r->title);

						g_string_append_printf(out, "<a class=\"ai-cite\" href=\"%s\" rel=\"noreferrer\" "
						                       "title=\"%s\">%u</a>", href, title, (guint)n);
						p = close + 1;
						continue;
					}
				}
			}
			/* [text](url): only http(s); the URL is already escaped */
			if (close != NULL && close[1] == '(') {
				const gchar *url_end = strchr(close + 2, ')');

				if (url_end != NULL &&
				    (g_str_has_prefix(close + 2, "https://") || g_str_has_prefix(close + 2, "http://")) &&
				    memchr(close + 2, ' ', (gsize)(url_end - close - 2)) == NULL) {
					g_string_append(out, "<a href=\"");
					g_string_append_len(out, close + 2, url_end - (close + 2));
					g_string_append(out, "\" rel=\"noreferrer nofollow\">");
					g_string_append_len(out, p + 1, close - (p + 1));
					g_string_append(out, "</a>");
					p = url_end + 1;
					continue;
				}
			}
		}
		g_string_append_c(out, *p);
		p++;
	}
}

typedef enum
{
	BLOCK_NONE,
	BLOCK_PARAGRAPH,
	BLOCK_UL,
	BLOCK_OL,
	BLOCK_CODE
} Block;

static void
close_block(
	GString  *out,
	Block    *block
){
	static const gchar * const closers[] = { "", "</p>", "</li></ul>", "</li></ol>", "</code></pre>" };

	g_string_append(out, closers[*block]);
	*block = BLOCK_NONE;
}

/* "1. " / "12. " prefix length, or 0 */
static gsize
ordered_marker(
	const gchar  *line
){
	gsize digits = strspn(line, "0123456789");

	if (digits > 0 && digits <= 3 && line[digits] == '.' && line[digits + 1] == ' ')
		return digits + 2;
	return 0;
}

/**
 * lrs_ai_markdown_to_html:
 * @markdown: (nullable): model output
 * @sources: (element-type LrsResult) (nullable): the numbered results
 *   [n] citations refer to
 *
 * Returns: (transfer full): safe HTML
 */
gchar *
lrs_ai_markdown_to_html(
	const gchar  *markdown,
	GPtrArray    *sources
){
	GString *out = g_string_new(NULL);
	g_auto(GStrv) lines = NULL;
	Block block = BLOCK_NONE;
	guint i;

	if (markdown == NULL)
		return g_string_free(out, FALSE);
	lines = g_strsplit(markdown, "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		g_autofree gchar *escaped = NULL;
		gchar *line = lines[i];
		gchar *trimmed;
		gsize marker;

		g_strchomp(line);
		trimmed = line + strspn(line, " \t");
		/* ``` toggles a code block; its lines are kept verbatim (escaped) */
		if (g_str_has_prefix(trimmed, "```")) {
			if (block == BLOCK_CODE) {
				close_block(out, &block);
			} else {
				close_block(out, &block);
				g_string_append(out, "<pre><code>");
				block = BLOCK_CODE;
			}
			continue;
		}
		escaped = lrs_text_escape_html(block == BLOCK_CODE ? line : trimmed);
		if (block == BLOCK_CODE) {
			g_string_append(out, escaped);
			g_string_append_c(out, '\n');
			continue;
		}
		if (*trimmed == '\0') {
			close_block(out, &block);
			continue;
		}
		/* headings become h4: the panel sits under the page's own headings */
		if (trimmed[0] == '#') {
			gsize level = strspn(trimmed, "#");

			if (level <= 3 && trimmed[level] == ' ') {
				g_autofree gchar *heading = lrs_text_escape_html(trimmed + level + 1);

				close_block(out, &block);
				g_string_append(out, "<h4>");
				append_inline(out, heading, sources);
				g_string_append(out, "</h4>");
				continue;
			}
		}
		/* list items */
		if ((trimmed[0] == '-' || trimmed[0] == '*') && trimmed[1] == ' ') {
			g_autofree gchar *item = lrs_text_escape_html(trimmed + 2);

			if (block == BLOCK_UL) {
				g_string_append(out, "</li><li>");
			} else {
				close_block(out, &block);
				g_string_append(out, "<ul><li>");
				block = BLOCK_UL;
			}
			append_inline(out, item, sources);
			continue;
		}
		if ((marker = ordered_marker(trimmed)) > 0) {
			g_autofree gchar *item = lrs_text_escape_html(trimmed + marker);

			if (block == BLOCK_OL) {
				g_string_append(out, "</li><li>");
			} else {
				close_block(out, &block);
				g_string_append(out, "<ol><li>");
				block = BLOCK_OL;
			}
			append_inline(out, item, sources);
			continue;
		}
		/* a continuation line joins the open paragraph or list item */
		if (block == BLOCK_PARAGRAPH || block == BLOCK_UL || block == BLOCK_OL) {
			g_string_append_c(out, ' ');
		} else {
			g_string_append(out, "<p>");
			block = BLOCK_PARAGRAPH;
		}
		append_inline(out, escaped, sources);
	}
	close_block(out, &block);
	return g_string_free(out, FALSE);
}

/**
 * lrs_ai_build_prompt:
 * @query: the search query
 * @sources: (element-type LrsResult): the numbered results
 * @excerpts: (element-type utf8) (nullable): page text per source, same
 *   order; %NULL or "" entries are skipped
 *
 * Returns: (transfer full): the first user message of a conversation
 */
gchar *
lrs_ai_build_prompt(
	const gchar  *query,
	GPtrArray    *sources,
	GPtrArray    *excerpts
){
	GString *out = g_string_new(NULL);
	guint i;

	g_string_append_printf(out, "Search query: %s\n\nSearch results:\n", query);
	for (i = 0; i < sources->len; i++) {
		LrsResult *r = g_ptr_array_index(sources, i);

		g_string_append_printf(out, "[%u] %s\n    %s\n", i + 1, r->title != NULL ? r->title : r->url, r->url);
		if (r->snippet != NULL && r->snippet[0] != '\0')
			g_string_append_printf(out, "    %s\n", r->snippet);
	}
	for (i = 0; excerpts != NULL && i < excerpts->len; i++) {
		const gchar *text = g_ptr_array_index(excerpts, i);

		if (text == NULL || text[0] == '\0')
			continue;
		g_string_append_printf(out, "\nPage text of [%u]:\n%s\n", i + 1, text);
	}
	g_string_append(out, "\nSummarize what these results say about the query, citing them.");
	return g_string_free(out, FALSE);
}

/**
 * lrs_ai_research_system_prompt:
 *
 * The built-in instructions for deep research: a longer, structured,
 * fully cited answer from the text of the pages read.
 * modules.ai.system_prompt replaces these too.
 *
 * Returns: (transfer none): the instructions
 */
const gchar *
lrs_ai_research_system_prompt(void)
{
	return
	"You are the research assistant of libresearch, a metasearch engine. You are given a "
	"question and the text of several numbered web pages that were selected as relevant to "
	"it. Write a researched answer in Markdown from that material only. Start with a direct "
	"answer in two or three sentences, then give the details under short headings. Cite "
	"every factual statement with the numbers of the pages that support it, as [1], [2], "
	"right after the statement. Where pages disagree, say so and cite each side. End with a "
	"short \"Gaps\" section naming what the pages do not answer. Do not list the sources at "
	"the end: the page shows them. Do not say what you are about to do; begin with the "
	"answer itself. Never invent a source, a "
	"URL or a quotation. You have no tools; do not try to open files, run commands or browse.";
}

/**
 * lrs_ai_research_select:
 * @pool: (element-type LrsResult): ranked results, best first
 * @max: the most sources to return
 * @min_relevance: the lowest relevance (0-1) a judged result needs
 * @judged: (out) (optional): %TRUE when a relevance filter judged the
 *   results and the selection is by relevance
 *
 * Picks the pages deep research reads. When a relevance filter (the
 * decide module) judged the results, those judged at least
 * @min_relevance, in rank order; otherwise, or when none qualifies, the
 * top @max results.
 *
 * Returns: (transfer container) (element-type LrsResult): the sources
 */
GPtrArray *
lrs_ai_research_select(
	GPtrArray  *pool,
	guint       max,
	gdouble     min_relevance,
	gboolean   *judged
){
	GPtrArray *out = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_result_unref);
	gboolean any_judged = FALSE;
	guint i;

	for (i = 0; i < pool->len; i++)
		any_judged |= ((LrsResult *)g_ptr_array_index(pool, i))->relevance >= 0.0;
	for (i = 0; any_judged && i < pool->len && out->len < max; i++) {
		LrsResult *r = g_ptr_array_index(pool, i);

		if (r->relevance >= min_relevance)
			g_ptr_array_add(out, lrs_result_ref(r));
	}
	if (out->len == 0) {
		any_judged = FALSE;
		for (i = 0; i < pool->len && out->len < max; i++)
			g_ptr_array_add(out, lrs_result_ref(g_ptr_array_index(pool, i)));
	}
	if (judged != NULL)
		*judged = any_judged;
	return out;
}

/**
 * lrs_ai_build_research_prompt:
 * @query: the search query
 * @sources: (element-type LrsResult): the numbered pages
 * @excerpts: (element-type utf8): page text per source, same order;
 *   %NULL entries were not readable and fall back to the snippet
 *
 * Returns: (transfer full): the first user message of a deep research
 *   conversation
 */
gchar *
lrs_ai_build_research_prompt(
	const gchar  *query,
	GPtrArray    *sources,
	GPtrArray    *excerpts
){
	GString *out = g_string_new(NULL);
	guint i;

	g_string_append_printf(out, "Research question: %s\n\nSources:\n", query);
	for (i = 0; i < sources->len; i++) {
		LrsResult *r = g_ptr_array_index(sources, i);

		g_string_append_printf(out, "[%u] %s\n    %s\n", i + 1, r->title != NULL ? r->title : r->url, r->url);
	}
	for (i = 0; i < sources->len; i++) {
		LrsResult *r = g_ptr_array_index(sources, i);
		const gchar *text = excerpts != NULL && i < excerpts->len ? g_ptr_array_index(excerpts, i) : NULL;

		if (text != NULL && text[0] != '\0')
			g_string_append_printf(out, "\nText of [%u]:\n%s\n", i + 1, text);
		else if (r->snippet != NULL && r->snippet[0] != '\0')
			g_string_append_printf(out, "\nText of [%u] (page not readable; search snippet only):\n%s\n",
			                       i + 1, r->snippet);
	}
	g_string_append(out, "\nWrite a researched answer to the question from these sources, citing them.");
	return g_string_free(out, FALSE);
}
