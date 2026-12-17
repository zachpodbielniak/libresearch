/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* web-help.c - the /help page: using and configuring libresearch */

#include "web-app.h"

#include <string.h>

/*
 * The help page is rendered from the running instance, not from static
 * text: the bang list, the engines per category, the themes, the extra
 * instant-answer providers from modules and the instance's own URL all
 * come from the live context, so the page is accurate for this
 * installation. Every value is escaped like any other page.
 */

typedef struct
{
	const gchar  *anchor;
	const gchar  *title;
} Section;

static const Section sections[] = {
	{ "searching", "Searching" },
	{ "categories", "Categories & engines" },
	{ "bangs", "Bangs" },
	{ "answers", "Instant answers" },
	{ "tips", "Search tips" },
	{ "lql", "Queries (LQL)" },
	{ "settings", "Your settings" },
	{ "privacy", "Privacy" },
	{ "tools", "Browser, API & CLI" },
	{ "configure", "Running your own" },
};

static const struct {
	LrsCategory   category;
	const gchar  *label;
	const gchar  *blurb;
} categories[] = {
	{ LRS_CATEGORY_WEB, "Web", "General web pages from several independent indexes, merged and ranked together." },
	{ LRS_CATEGORY_IMAGES, "Images", "Image results shown as a grid; thumbnails load through this server." },
	{ LRS_CATEGORY_VIDEOS, "Videos", "Videos with thumbnails, duration, channel and views where available." },
	{ LRS_CATEGORY_NEWS, "News", "Recent articles with publication dates; combine with a time range." },
	{ LRS_CATEGORY_CODE, "Code", "Repositories, packages, Q&A and developer discussions." },
};

static const struct {
	const gchar  *provider;
	const gchar  *title;
	const gchar  *description;
	const gchar  *examples[3];
} answers[] = {
	{ "calculator", "Calculator", "Arithmetic with precedence, powers, factorials, functions and constants.",
	  { "2^10 + sqrt(144)", "(17 % 5) * 3!", "sin(pi / 2)" } },
	{ "units", "Unit conversion", "Length, mass, volume, time, area, data, speed and temperature.",
	  { "10 km to mi", "100 F in C", "1 GiB in MB" } },
	{ "currency", "Currency", "Live exchange rates for 40+ currencies.",
	  { "100 usd to eur", "2500 jpy in gbp", NULL } },
	{ "colour", "Colours", "HEX and RGB colours converted, with a swatch.",
	  { "#cba6f7", "rgb(137, 180, 250)", NULL } },
	{ "timestamp", "UNIX time", "Timestamps to dates, and the current UNIX time.",
	  { "unix 1700000000", "unix time", NULL } },
	{ "dictionary", "Dictionary", "Definitions from Wiktionary.",
	  { "define serendipity", "ephemeral meaning", NULL } },
	{ "wikipedia", "Wikipedia", "A summary of the matching article, when the title fits your query.",
	  { "GObject", "Ada Lovelace", NULL } },
};

static void
open_section(
	GString      *out,
	const gchar  *anchor,
	const gchar  *title,
	const gchar  *lead
){
	g_string_append_printf(out, "<section class=\"help-section\" id=\"%s\"><h2>%s"
	                       "<a class=\"anchor\" href=\"#%s\" aria-label=\"Link to this section\">#</a></h2>",
	                       anchor, title, anchor);
	if (lead != NULL)
		g_string_append_printf(out, "<p class=\"lead\">%s</p>", lead);
}

static void
close_section(
	GString  *out
){
	g_string_append(out, "</section>\n");
}

/* A clickable example: runs the query in this instance. */
static void
example_link(
	GString      *out,
	const gchar  *query,
	const gchar  *category
){
	g_autofree gchar *encoded = g_uri_escape_string(query, NULL, FALSE);
	g_autofree gchar *href = g_strdup_printf("/search?q=%s%s%s", encoded,
	                                         category != NULL ? "&category=" : "",
	                                         category != NULL ? category : "");
	g_autofree gchar *href_escaped = web_escape(href);
	g_autofree gchar *text = web_escape(query);

	g_string_append_printf(out, "<a class=\"example\" href=\"%s\"><code>%s</code></a>", href_escaped, text);
}

static void
code_block(
	GString      *out,
	const gchar  *label,
	const gchar  *text
){
	g_autofree gchar *escaped = web_escape(text);

	g_string_append(out, "<figure class=\"code\">");
	if (label != NULL)
		g_string_append_printf(out, "<figcaption>%s</figcaption>", label);
	g_string_append_printf(out, "<pre><code>%s</code></pre></figure>", escaped);
}

/* ------------------------------------------------------------------------ */
/* Sections                                                                 */
/* ------------------------------------------------------------------------ */

static void
section_searching(
	GString  *out
){
	open_section(out, "searching", "Searching",
		"Type a query and press <kbd>Enter</kbd>. libresearch asks several search engines at once, "
		"merges what they return and ranks pages that more engines agree on higher.");
	g_string_append(out,
		"<div class=\"cards two\">"
		"<div class=\"card\"><h3>Reading results</h3><p>Each result shows the site, the title, a snippet "
		"and small badges naming the engines that found it. More badges usually means a more reliable "
		"hit. Results link straight to the site: nothing passes through this server.</p></div>"
		"<div class=\"card\"><h3>Engine status</h3><p>The <em>engines</em> box beside the results lists "
		"every engine that was asked and how it answered: <span class=\"state-ok\">ok</span>, "
		"<span class=\"state-empty\">empty</span>, <span class=\"state-blocked\">blocked</span>, "
		"<span class=\"state-timeout\">timeout</span>. Engines that keep refusing are paused for a "
		"while and shown as <span class=\"state-suspended\">suspended</span>.</p></div>"
		"<div class=\"card\"><h3>More results</h3><p>Scroll to the end to load the next page in place, "
		"or turn that off in settings to get previous/next buttons. Up to 50 pages.</p></div>"
		"<div class=\"card\"><h3>Keyboard</h3><dl class=\"keys\">"
		"<dt><kbd>/</kbd></dt><dd>focus the search box</dd>"
		"<dt><kbd>Esc</kbd></dt><dd>leave it and close suggestions</dd>"
		"<dt><kbd>Enter</kbd></dt><dd>search, or run the query on the <a href=\"/query\">query page</a></dd>"
		"<dt><kbd>Shift</kbd>+<kbd>Enter</kbd></dt><dd>a new line in the search box or the query editor "
		"(multi-line LQL); drag the search box's corner to make it taller or shorter</dd>"
		"<dt><kbd>Tab</kbd></dt><dd>move through results and links</dd></dl></div>"
		"</div>");
	close_section(out);
}

static void
section_categories(
	GString     *out,
	WebApp      *app
){
	g_autoptr(GPtrArray) engines = lrs_context_list_engines(app->context);
	guint c;
	guint i;

	open_section(out, "categories", "Categories &amp; engines",
		"Pick a category with the tabs under the search box. Each category asks its own set of "
		"engines; these are the ones this instance uses.");
	g_string_append(out, "<div class=\"category-grid\">");
	for (c = 0; c < G_N_ELEMENTS(categories); c++) {
		guint shown = 0;

		g_string_append_printf(out, "<div class=\"card category\"><h3>%s</h3><p>%s</p><ul class=\"engine-list\">",
		                       categories[c].label, categories[c].blurb);
		for (i = 0; i < engines->len; i++) {
			LrsEngine *engine = g_ptr_array_index(engines, i);
			g_autofree gchar *name = NULL;
			g_autofree gchar *id = NULL;

			if (!lrs_engine_supports_category(engine, categories[c].category) ||
			    !lrs_engine_get_enabled(engine))
				continue;
			name = web_escape(lrs_engine_get_name(engine));
			id = web_escape(lrs_engine_get_id(engine));
			g_string_append_printf(out, "<li><span>%s</span><code>%s</code></li>", name, id);
			shown++;
		}
		if (shown == 0)
			g_string_append(out, "<li class=\"muted\">no engines enabled</li>");
		g_string_append(out, "</ul></div>");
	}
	g_string_append(out, "</div><p class=\"note\">You can switch individual engines off for yourself "
	                     "in <a href=\"/settings\">settings</a>. The ids are what the API and the "
	                     "<code>engines</code> parameter use.</p>");
	close_section(out);
}

static void
render_bang(
	GString        *out,
	const LrsBang  *bang
){
	g_autofree gchar *trigger = web_escape(bang->trigger);
	g_autofree gchar *name = web_escape(bang->name);
	g_autofree gchar *detail = NULL;

	if (bang->url != NULL) {
		g_autofree gchar *host = lrs_url_get_host(bang->url);

		detail = web_escape(host != NULL ? host : "");
	} else {
		GString *d = g_string_new(NULL);
		guint i;

		if (bang->category >= 0)
			g_string_append(d, lrs_category_to_string((LrsCategory)bang->category));
		for (i = 0; bang->engines != NULL && bang->engines[i] != NULL; i++)
			g_string_append_printf(d, "%s%s", d->len > 0 ? (i == 0 ? " \xc2\xb7 " : ", ") : "",
			                       bang->engines[i]);
		detail = web_escape(d->str);
		g_string_free(d, TRUE);
	}
	g_string_append_printf(out, "<li><code class=\"bang\">!%s</code><span class=\"bang-name\">%s</span>"
	                       "<small>%s</small></li>", trigger, name, detail);
}

static void
section_bangs(
	GString  *out,
	WebApp   *app
){
	g_autoptr(GPtrArray) bangs = lrs_bang_table_list(lrs_context_get_bangs(app->context));
	g_autoptr(GPtrArray) jumps = g_ptr_array_new();
	g_autoptr(GPtrArray) inside = g_ptr_array_new();
	guint i;

	/* the table lists bangs sorted by trigger; keep that order in both groups */
	for (i = 0; i < bangs->len; i++) {
		LrsBang *bang = g_ptr_array_index(bangs, i);

		g_ptr_array_add(bang->url != NULL ? jumps : inside, bang);
	}

	open_section(out, "bangs", "Bangs",
		"A bang is a <code>!word</code> anywhere in your query. Some jump straight to another site's "
		"search; others keep you here but change what is searched. Unknown bangs are searched as "
		"ordinary text.");
	g_string_append(out, "<div class=\"cards two\"><div class=\"card\"><h3>Try them</h3><ul class=\"examples\">");
	g_string_append(out, "<li>");
	example_link(out, "!w Ada Lovelace", NULL);
	g_string_append(out, "<span>open Wikipedia's search</span></li><li>");
	example_link(out, "gobject signals !gh", NULL);
	g_string_append(out, "<span>the bang can go at the end, too</span></li><li>");
	example_link(out, "!img northern lights", NULL);
	g_string_append(out, "<span>image search here</span></li><li>");
	example_link(out, "!rs yaml parser", NULL);
	g_string_append(out, "<span>only Rust crates and GitHub</span></li></ul></div>"
		"<div class=\"card\"><h3>Feeling lucky</h3><p>A lone <code>!</code> in the query takes you straight "
		"to the first result.</p><ul class=\"examples\"><li>");
	example_link(out, "! archwiki systemd timers", NULL);
	g_string_append(out, "<span>go directly to the top hit</span></li></ul></div></div>");

	g_string_append_printf(out, "<h3 class=\"sub\">Search within libresearch <span class=\"count\">%u</span></h3>"
	                       "<ul class=\"bang-grid\">", inside->len);
	for (i = 0; i < inside->len; i++)
		render_bang(out, g_ptr_array_index(inside, i));
	g_string_append_printf(out, "</ul><h3 class=\"sub\">Jump to another site <span class=\"count\">%u</span></h3>"
	                       "<ul class=\"bang-grid\">", jumps->len);
	for (i = 0; i < jumps->len; i++)
		render_bang(out, g_ptr_array_index(jumps, i));
	g_string_append(out, "</ul><p class=\"note\">The operator can add or replace bangs in the "
	                     "configuration (<a href=\"#configure\">see below</a>).</p>");
	close_section(out);
}

static void
section_answers(
	GString  *out,
	WebApp   *app
){
	GPtrArray *providers = lrs_context_get_infobox_providers(app->context);
	g_autoptr(GString) extra = g_string_new(NULL);
	guint i;
	guint j;

	open_section(out, "answers", "Instant answers",
		"Some questions are answered directly, in a box beside the results. Click an example to try it.");
	g_string_append(out, "<div class=\"answer-grid\">");
	for (i = 0; i < G_N_ELEMENTS(answers); i++) {
		g_string_append_printf(out, "<div class=\"card answer-card\"><h3>%s</h3><p>%s</p><div class=\"chips\">",
		                       answers[i].title, answers[i].description);
		for (j = 0; j < G_N_ELEMENTS(answers[i].examples) && answers[i].examples[j] != NULL; j++)
			example_link(out, answers[i].examples[j], NULL);
		g_string_append(out, "</div></div>");
	}
	g_string_append(out, "</div>");

	/* answers contributed by modules on this instance */
	for (i = 0; i < providers->len; i++) {
		const gchar *id = lrs_infobox_provider_get_id(g_ptr_array_index(providers, i));
		gboolean builtin = FALSE;

		for (j = 0; j < G_N_ELEMENTS(answers); j++)
			builtin = builtin || g_strcmp0(answers[j].provider, id) == 0;
		if (!builtin) {
			g_autofree gchar *escaped = web_escape(id);

			g_string_append_printf(extra, "%s<code>%s</code>", extra->len > 0 ? ", " : "", escaped);
		}
	}
	if (extra->len > 0)
		g_string_append_printf(out, "<p class=\"note\">Also on this instance, from modules: %s.</p>", extra->str);
	close_section(out);
}

static void
section_tips(
	GString  *out
){
	open_section(out, "tips", "Search tips", NULL);
	g_string_append(out,
		"<div class=\"cards\">"
		"<div class=\"card\"><h3>Engine operators</h3><p>Your query is passed to every engine as typed, so "
		"the operators most engines understand work here too: <code>\"exact phrase\"</code>, "
		"<code>-exclude</code>, <code>site:example.org</code>. Support varies by engine.</p></div>"
		"<div class=\"card\"><h3>Pick the right category</h3><p>Programming questions do best under "
		"<strong>Code</strong> (repositories, packages, Stack Overflow). For current events use "
		"<strong>News</strong>.</p></div>"
		"<div class=\"card\"><h3>Few or no results?</h3><p>Check the engines box: if engines are "
		"<span class=\"state-blocked\">blocked</span> they are rate-limiting this server, and results "
		"will return when they recover. Otherwise try fewer or different words.</p></div>"
		"<div class=\"card\"><h3>Dead or changed page?</h3><p>Use the <em>archived: Wayback \xc2\xb7 "
		"archive.today</em> links under a result to open its newest saved copy. Turn them off in "
		"<a href=\"/settings\">settings</a> if you never need them.</p></div>"
		"<div class=\"card\"><h3>Reading a result</h3><p>Your words are <mark>marked</mark> in each snippet. "
		"The chips list the engines that found it; when they light up in the accent colour, several "
		"engines agree, which is usually a good sign.</p></div>"
		"<div class=\"card\"><h3>Read Wikipedia here</h3><p><a href=\"/wiki\">Wiki</a> searches Wikipedia alone and "
		"opens articles in the reader view. Links between articles stay in the reader; an arrow marks those that "
		"lead out.</p></div>"
		"<div class=\"card\"><h3>Hide sites you dislike</h3><p>Add domains under <em>Blocked sites</em> in "
		"<a href=\"/settings\">settings</a>; subdomains are included.</p></div>"
		"</div>");
	close_section(out);
}

static void
section_settings(
	GString   *out,
	WebApp    *app,
	WebPrefs  *prefs
){
	g_autoptr(GPtrArray) themes = web_theme_names(app);
	g_autofree gchar *current = web_escape(prefs->theme);
	guint i;

	open_section(out, "settings", "Your settings",
		"<a href=\"/settings\">Settings</a> change how this site looks and searches for you. They are "
		"stored in a cookie in your browser only, never on the server, and apply until you clear it.");
	g_string_append(out,
		"<div class=\"cards two\">"
		"<div class=\"card\"><h3>Appearance</h3><p>Choose a theme and an accent colour; changes preview "
		"instantly.</p><ul class=\"theme-list\">");
	for (i = 0; i < themes->len; i++) {
		g_autofree gchar *name = web_escape(g_ptr_array_index(themes, i));

		g_string_append_printf(out, "<li%s>%s</li>",
		                       g_strcmp0(g_ptr_array_index(themes, i), prefs->theme) == 0 ? " class=\"current\"" : "",
		                       name);
	}
	g_string_append_printf(out, "</ul><p class=\"muted\">Current: <code>%s</code></p></div>", current);
	g_string_append(out,
		"<div class=\"card\"><h3>Search</h3><p>Default category, safe-search level, result language, "
		"opening results in a new tab, infinite scrolling and search suggestions.</p></div>"
		"<div class=\"card\"><h3>Engines</h3><p>Untick engines you never want asked. Naming an engine "
		"explicitly (for example with a bang) still uses it.</p></div>"
		"<div class=\"card\"><h3>Blocked sites</h3><p>One domain per line, such as "
		"<code>pinterest.com</code>; those results never appear for you.</p></div>"
		"</div>");
	close_section(out);
}

static void
section_privacy(
	GString  *out,
	WebApp   *app
){
	gboolean logs = lrs_config_get_bool(web_app_config(app), "privacy.log_queries");

	open_section(out, "privacy", "Privacy", NULL);
	g_string_append_printf(out,
		"<ul class=\"checks\">"
		"<li><strong>%s</strong></li>"
		"<li><strong>No tracking.</strong> Result links go straight to the site; there are no "
		"analytics, ads, or third-party scripts.</li>"
		"<li><strong>Engines never see you.</strong> They receive only the query, from this server.</li>"
		"<li><strong>Images through this server</strong> (when enabled), so image hosts do not see your "
		"address either.</li>"
		"<li><strong>Preferences stay in your browser</strong> in a cookie; no account, no profile.</li>"
		"</ul>",
		logs ? "This instance logs query text (its operator turned this on)."
		     : "Queries are not logged. Only which engines answered is recorded.");
	close_section(out);
}

/* LQL: what the search box and /query accept, with runnable examples
 * (examples go through /search, which sends LQL on to /query). */
static void
section_lql(
	GString  *out,
	WebApp   *app
){
	static const gchar * const examples[] = {
		"gtk4 list view | filter site(\"docs.gtk.org\")",
		"rust async | filter not site(\"reddit.com\") and filetype(\"pdf\")",
		"lql: search \"yaml parser\", category: CODE | filter extra.stars > 100 | sort extra.stars DESC",
		"wayland compositor | summarize n = count(), by: {host} | sort n DESC",
		"lql: search \"fedora\", category: NEWS | filter published >= now() - 7d",
		NULL
	};
	guint i;

	open_section(out, "lql", "Queries (LQL)",
		"Type <code>TEXT | COMMAND ...</code> or start with <code>lql:</code> to filter, reshape and "
		"summarize results with LQL, the libre query language. Filters right after a search are sent to "
		"each engine in its own operators (<code>site:</code>, <code>filetype:</code>, quotes, "
		"<code>OR</code>, ...) and checked again here, so every engine supports every filter.");
	if (!lrs_config_get_bool(web_app_config(app), "lql.enabled")) {
		g_string_append(out, "<p>This instance does not accept LQL queries.</p>");
		close_section(out);
		return;
	}
	/* each example runs in this instance, shown highlighted */
	g_string_append(out, "<div class=\"examples\">");
	for (i = 0; examples[i] != NULL; i++) {
		g_autofree gchar *encoded = g_uri_escape_string(examples[i], NULL, FALSE);
		g_autofree gchar *highlighted = web_lql_highlight_html(app, examples[i]);

		g_string_append_printf(out, "<a class=\"example\" href=\"/search?q=%s\"><code class=\"lql-code\">%s</code></a>",
		                       encoded, highlighted);
	}
	g_string_append(out, "</div>");
	g_string_append(out,
		"<div class=\"cards two\">"
		"<div class=\"card\"><h3>Search predicates</h3><p><code>site(\"x.org\")</code>, "
		"<code>filetype(\"pdf\")</code>, <code>intitle(\"t\")</code>, <code>inurl(\"t\")</code>, "
		"<code>intext(\"t\")</code>, <code>phrase(\"a b\")</code>, <code>host == \"h\"</code>, "
		"<code>published &gt;= now() - 7d</code>, <code>extra.stars &gt; 100</code>; combine with "
		"<code>and</code>, <code>or</code>, <code>not</code>.</p></div>"
		"<div class=\"card\"><h3>Commands</h3><p><code>filter</code>, <code>fields</code>, "
		"<code>sort</code>, <code>limit</code>, <code>dedup</code>, <code>summarize</code>, "
		"<code>expand</code>, <code>parse</code>, <code>append</code>. Columns: url, title, snippet, "
		"host, published, engines, score, extra.</p></div>"
		"</div>"
		"<p>The <a href=\"/query\">query page</a> has an editor and can explain a query: which "
		"operators each engine receives and what is checked here. Machines use "
		"<code>/api/v1/query?q=...</code> (add <code>&amp;format=rss</code> for a feed).</p>");
	if (web_ext_find(app, "research") != NULL)
		g_string_append(out,
			"<p><strong>Research.</strong> <a href=\"/research\">Research mode</a> answers a question from "
			"the web: it searches, reads the best pages and has the model write an answer that cites them. "
			"In LQL it is the source <code>research \"question\", deep: TRUE</code>; machines use "
			"<code>/api/v1/research?q=...</code>.</p>");
	if (web_saved_available(app))
		g_string_append(out,
			"<p><strong>Saved queries.</strong> <em>Save</em> next to a query's row count keeps it on the "
			"<a href=\"/saved\">saved queries</a> page with its own RSS feed. Each time a feed reader polls "
			"the feed the query runs again, and rows it has not seen before arrive as new items, so the feed "
			"monitors the query.</p>");
	close_section(out);
}

static void
section_tools(
	GString      *out,
	const gchar  *base
){
	g_autofree gchar *curl1 = g_strdup_printf("curl '%s/api/v1/search?q=gobject&limit=5'", base);
	g_autofree gchar *curl2 = g_strdup_printf(
		"curl '%s/api/v1/search?q=yaml+parser&category=code&fields=url,title'\n"
		"curl '%s/api/v1/fetch?url=https%%3A%%2F%%2Fexample.org&archive=fallback'", base, base);
	g_autofree gchar *cli = g_strdup_printf(
		"libresearch --server %s search --json 'rust async runtime'\n"
		"libresearch --server %s fetch --plain https://example.org/article\n"
		"libresearch --server %s fetch --archive https://example.org/gone   # Wayback copy if dead\n"
		"libresearch --server %s search --fzf emacs   # pick results in fzf, read them", base, base, base, base);
	g_autofree gchar *base_escaped = web_escape(base);

	open_section(out, "tools", "Browser, API &amp; CLI", NULL);
	g_string_append_printf(out,
		"<div class=\"cards two\">"
		"<div class=\"card\"><h3>Add to your browser</h3><p>This site advertises itself as a search "
		"engine: use your browser's <em>add search engine</em> option on any page. If you need a URL "
		"template: <code>%s/search?q=%%s</code></p></div>"
		"<div class=\"card\"><h3>SearXNG-compatible</h3><p>Tools that talk to SearXNG work unchanged: "
		"point them at <code>%s/</code> (they use <code>/search?format=json</code>).</p></div>"
		"</div>", base_escaped, base_escaped);
	g_string_append(out, "<p>The REST API answers JSON (or YAML, CSV, RSS) and describes itself at "
	                     "<a href=\"/api/v1/openapi.yaml\"><code>/api/v1/openapi.yaml</code></a>.</p>");
	code_block(out, "REST API", curl1);
	code_block(out, NULL, curl2);
	g_string_append(out, "<p>The <code>libresearch</code> command line tool (built for scripts and AI "
	                     "agents) can use this instance too:</p>");
	code_block(out, "CLI", cli);
	close_section(out);
}

static void
section_configure(
	GString  *out
){
	open_section(out, "configure", "Running your own",
		"libresearch is free software (AGPL-3.0-or-later) and runs on a laptop or a server. Operators "
		"configure it with one YAML file; every setting has a sensible default.");
	g_string_append(out,
		"<div class=\"steps\">"
		"<div class=\"step\"><span class=\"num\">1</span><div><h3>Build</h3><p>GLib, libsoup, json-glib, "
		"libxml2 and libyaml are the only dependencies.</p></div></div>"
		"<div class=\"step\"><span class=\"num\">2</span><div><h3>Configure</h3><p>Put settings in "
		"<code>~/.config/libresearch/config.yaml</code> (or <code>/etc/libresearch/config.yaml</code>); "
		"keep only what you change.</p></div></div>"
		"<div class=\"step\"><span class=\"num\">3</span><div><h3>Run</h3><p><code>libresearchd</code> "
		"serves this site; <code>libresearchd --generate-systemd-service</code> prints a ready service "
		"file.</p></div></div>"
		"</div>");
	code_block(out, "Build and run",
		"git clone --recurse-submodules https://git.podbielniak.com/zachpodbielniak/libresearch.git && cd libresearch\n"
		"make -j8 && make tests\n"
		"./build/release/libresearchd            # http://127.0.0.1:8087/\n"
		"libresearch config defaults             # every setting, commented\n"
		"libresearch config check                # validate your configuration");
	code_block(out, "~/.config/libresearch/config.yaml",
		"server:\n"
		"  port: 8087\n"
		"  public: false          # true when hosting for others (rate limits, secure cookies)\n"
		"search:\n"
		"  default_category: web\n"
		"  timeout_ms: 4000\n"
		"ui:\n"
		"  theme: catppuccin-mocha\n"
		"  accent: mauve\n"
		"engines:\n"
		"  startpage: { enabled: false }\n"
		"  ddg: { weight: 1.5 }               # trust an engine more\n"
		"lenses:\n"
		"  block: [pinterest.com]\n"
		"  boost: { wikipedia.org: 1.5 }\n"
		"  rewrite: { reddit.com: old.reddit.com }\n"
		"bangs:\n"
		"  - { trigger: aw, name: ArchWiki, url: \"https://wiki.archlinux.org/index.php?search={query}\" }\n"
		"  - { trigger: rs, name: Rust, category: code, engines: [crates, github] }");
	g_string_append(out,
		"<div class=\"cards two\">"
		"<div class=\"card\"><h3>Engines</h3><p>New engines are a small YAML file in "
		"<code>~/.config/libresearch/engines/</code>: a URL template and the selectors for each field.</p></div>"
		"<div class=\"card\"><h3>Plugins</h3><p>Native modules or C scripts in "
		"<code>~/.config/libresearch/plugins/</code> add engines, instant answers, query rewriters, "
		"result filters and themes.</p></div>"
		"<div class=\"card\"><h3>Themes</h3><p>Drop a CSS file defining the 26 Catppuccin colour roles into "
		"<code>~/.config/libresearch/themes/</code>.</p></div>"
		"<div class=\"card\"><h3>Hosting</h3><p>Set <code>server.public: true</code>, put it behind a TLS "
		"reverse proxy and list the proxy in <code>server.trusted_proxies</code>. Optionally require API "
		"tokens.</p></div>"
		"</div>"
		"<p class=\"note\">The full documentation (configuration reference, API, engines, plugins, "
		"security) ships with libresearch in <code>docs/</code>.</p>");
	close_section(out);
}

/* ------------------------------------------------------------------------ */
/* Page                                                                     */
/* ------------------------------------------------------------------------ */

static HtmxResponse *
handle_help(
	HtmxRequest  *request,
	GHashTable   *params,
	gpointer      user_data
){
	WebApp *app = user_data;
	g_autoptr(WebPrefs) prefs = web_prefs_from_request(app, request);
	g_autoptr(GString) out = g_string_new(NULL);
	g_autofree gchar *base = web_base_url(app, request);
	guint i;

	(void)params;
	web_page_open(out, app, prefs, "Help");
	web_page_topbar(out, prefs, NULL, prefs->category);

	g_string_append(out,
		"<div class=\"help\"><header class=\"help-hero\"><h1>How to use libresearch</h1>"
		"<p>A private metasearch engine: one query, many engines, no tracking. Everything below is "
		"live for this instance.</p><div class=\"chips\">");
	for (i = 0; i < G_N_ELEMENTS(sections); i++)
		g_string_append_printf(out, "<a class=\"chip\" href=\"#%s\">%s</a>", sections[i].anchor, sections[i].title);
	g_string_append(out, "</div></header><div class=\"help-layout\"><nav class=\"help-toc\" "
	                     "aria-label=\"On this page\"><p>On this page</p><ol>");
	for (i = 0; i < G_N_ELEMENTS(sections); i++)
		g_string_append_printf(out, "<li><a href=\"#%s\">%s</a></li>", sections[i].anchor, sections[i].title);
	g_string_append(out, "</ol></nav><main class=\"help-body\">");

	section_searching(out);
	section_categories(out, app);
	section_bangs(out, app);
	section_answers(out, app);
	section_tips(out);
	section_lql(out, app);
	section_settings(out, app, prefs);
	section_privacy(out, app);
	section_tools(out, base);
	section_configure(out);

	g_string_append(out, "</main></div></div>\n");
	web_page_close(out);
	return web_html_response(out, 200);
}

/**
 * web_help_register:
 * @app: the application
 * @router: the router
 *
 * Registers /help.
 */
void
web_help_register(
	WebApp      *app,
	HtmxRouter  *router
){
	htmx_router_get(router, "/help", handle_help, app);
}
