/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-config.c - schema-driven layered configuration */

#include "lrs-error.h"
#include "config/lrs-config.h"

#include <string.h>

/*
 * Free-form sections: their contents are interpreted by their owners
 * (engine definitions, modules, lenses, bangs), so the core schema does
 * not validate keys beneath them. Mappings merge layer by layer; any other
 * value (including a list) is replaced by the later layer.
 */
static const gchar * const map_sections[] = {
	"engines", "modules", "lenses", "bangs", NULL
};

#define ACCENTS "rosewater|flamingo|pink|mauve|red|maroon|peach|yellow|green|teal|sky|sapphire|blue|lavender"

/*
 * The schema. Keep it ordered by section: the generated example
 * configuration and the reference documentation follow this order.
 */
static const LrsConfigKey schema[] = {
	/* server */
	{ "server.host", LRS_CONFIG_TYPE_STRING, "127.0.0.1", 0, 0, NULL,
	  "Address libresearchd listens on; use 0.0.0.0 or :: to accept remote clients", LRS_CONFIG_KEY_RESTART },
	{ "server.port", LRS_CONFIG_TYPE_INT, "8087", 1, 65535, NULL,
	  "TCP port libresearchd listens on", LRS_CONFIG_KEY_RESTART },
	{ "server.public", LRS_CONFIG_TYPE_BOOL, "false", 0, 0, NULL,
	  "Hosted mode: Secure cookies, rate limiting on, stricter defaults", LRS_CONFIG_KEY_NONE },
	{ "server.base_url", LRS_CONFIG_TYPE_STRING, "", 0, 0, NULL,
	  "Public URL of this instance (for OpenSearch and absolute links); empty derives it from the request", LRS_CONFIG_KEY_NONE },
	{ "server.trusted_proxies", LRS_CONFIG_TYPE_STRV, "127.0.0.1/32,::1/128", 0, 0, NULL,
	  "CIDRs whose X-Forwarded-For header is trusted for the client address", LRS_CONFIG_KEY_NONE },
	{ "server.allowed_hosts", LRS_CONFIG_TYPE_STRV, "", 0, 0, NULL,
	  "Extra names this instance answers to when not public (\".lan\" matches subdomains, \"*\" any); IP addresses, localhost, this machine's name and base_url's host always work", LRS_CONFIG_KEY_NONE },

	/* search */
	{ "search.default_category", LRS_CONFIG_TYPE_CHOICE, "web", 0, 0, "web|images|videos|news|code",
	  "Category used when a request does not name one", LRS_CONFIG_KEY_NONE },
	{ "search.results_per_page", LRS_CONFIG_TYPE_INT, "20", 5, 100, NULL,
	  "Results returned per page after merging", LRS_CONFIG_KEY_NONE },
	{ "search.timeout_ms", LRS_CONFIG_TYPE_INT, "4000", 250, 60000, NULL,
	  "Default per-engine timeout in milliseconds", LRS_CONFIG_KEY_NONE },
	{ "search.straggler_ms", LRS_CONFIG_TYPE_INT, "1500", 0, 60000, NULL,
	  "Once an engine has answered with results, the slower ones get at most this many more milliseconds; 0 waits for each engine's own timeout", LRS_CONFIG_KEY_NONE },
	{ "search.safesearch", LRS_CONFIG_TYPE_CHOICE, "moderate", 0, 0, "off|moderate|strict",
	  "Default safe-search level", LRS_CONFIG_KEY_NONE },
	{ "search.language", LRS_CONFIG_TYPE_STRING, "en-US", 0, 0, NULL,
	  "Default result language tag", LRS_CONFIG_KEY_NONE },
	{ "search.autocomplete", LRS_CONFIG_TYPE_CHOICE, "duckduckgo", 0, 0, "duckduckgo|brave|none",
	  "Backend used for search-as-you-type suggestions", LRS_CONFIG_KEY_NONE },
	{ "search.infoboxes", LRS_CONFIG_TYPE_BOOL, "true", 0, 0, NULL,
	  "Compute instant answers (calculator, conversions, Wikipedia, ...)", LRS_CONFIG_KEY_NONE },
	{ "search.rrf_k", LRS_CONFIG_TYPE_INT, "60", 1, 1000, NULL,
	  "Reciprocal-rank-fusion constant; larger values flatten rank differences", LRS_CONFIG_KEY_NONE },

	/* http */
	{ "http.user_agents", LRS_CONFIG_TYPE_STRV, "", 0, 0, NULL,
	  "User-Agent strings rotated per request; empty uses the built-in list", LRS_CONFIG_KEY_NONE },
	{ "http.max_retries", LRS_CONFIG_TYPE_INT, "1", 0, 5, NULL,
	  "Retries for a transport failure (with another proxy when a list is configured)", LRS_CONFIG_KEY_NONE },
	{ "http.max_response_bytes", LRS_CONFIG_TYPE_INT, "4194304", 65536, 67108864, NULL,
	  "Largest engine response accepted, in bytes", LRS_CONFIG_KEY_NONE },

	/* proxy */
	{ "proxy.url", LRS_CONFIG_TYPE_STRING, "", 0, 0, NULL,
	  "Single outbound proxy (http://, socks5://, socks4://); wins over list_file", LRS_CONFIG_KEY_SECRET },
	{ "proxy.list_file", LRS_CONFIG_TYPE_STRING, "", 0, 0, NULL,
	  "File with one proxy URL per line, rotated per request", LRS_CONFIG_KEY_NONE },
	{ "proxy.randomize_credentials", LRS_CONFIG_TYPE_BOOL, "false", 0, 0, NULL,
	  "Random user:password per request (Tor stream isolation)", LRS_CONFIG_KEY_NONE },
	{ "proxy.max_failures", LRS_CONFIG_TYPE_INT, "3", 1, 100, NULL,
	  "Failures before a listed proxy is skipped until the list resets", LRS_CONFIG_KEY_NONE },

	/* cache */
	{ "cache.enabled", LRS_CONFIG_TYPE_BOOL, "true", 0, 0, NULL,
	  "Cache engine responses and infobox lookups", LRS_CONFIG_KEY_NONE },
	{ "cache.dir", LRS_CONFIG_TYPE_STRING, "", 0, 0, NULL,
	  "Cache directory; empty uses $XDG_CACHE_HOME/libresearch", LRS_CONFIG_KEY_RESTART },
	{ "cache.ttl_search", LRS_CONFIG_TYPE_INT, "3600", 0, 2592000, NULL,
	  "Seconds an engine response stays fresh", LRS_CONFIG_KEY_NONE },
	{ "cache.ttl_infobox", LRS_CONFIG_TYPE_INT, "86400", 0, 2592000, NULL,
	  "Seconds an infobox lookup stays fresh", LRS_CONFIG_KEY_NONE },
	{ "cache.ttl_media", LRS_CONFIG_TYPE_INT, "604800", 0, 2592000, NULL,
	  "Seconds a proxied image stays fresh", LRS_CONFIG_KEY_NONE },
	{ "cache.ttl_media_miss", LRS_CONFIG_TYPE_INT, "1800", 0, 86400, NULL,
	  "Seconds a failed or refused /proxy image is remembered (not fetched again); 0 never remembers", LRS_CONFIG_KEY_NONE },
	{ "cache.memory_entries", LRS_CONFIG_TYPE_INT, "256", 0, 100000, NULL,
	  "Entries kept in the in-memory front cache", LRS_CONFIG_KEY_NONE },
	{ "cache.max_disk_mb", LRS_CONFIG_TYPE_INT, "512", 1, 1048576, NULL,
	  "Disk budget; the oldest entries are evicted by the sweep", LRS_CONFIG_KEY_NONE },

	/* health */
	{ "health.suspend_base_s", LRS_CONFIG_TYPE_INT, "60", 1, 86400, NULL,
	  "First suspension after an engine blocks us; doubles on each repeat", LRS_CONFIG_KEY_NONE },
	{ "health.suspend_max_s", LRS_CONFIG_TYPE_INT, "86400", 1, 604800, NULL,
	  "Longest suspension", LRS_CONFIG_KEY_NONE },
	{ "health.failures_before_suspend", LRS_CONFIG_TYPE_INT, "3", 1, 100, NULL,
	  "Consecutive timeouts/errors before an engine is suspended", LRS_CONFIG_KEY_NONE },

	/* lql */
	{ "lql.enabled", LRS_CONFIG_TYPE_BOOL, "true", 0, 0, NULL,
	  "Accept LQL queries (libresearch query, /api/v1/query, /query and the search box shorthand)", LRS_CONFIG_KEY_NONE },
	{ "lql.max_query_chars", LRS_CONFIG_TYPE_INT, "4096", 64, 65536, NULL,
	  "Longest LQL query text", LRS_CONFIG_KEY_NONE },
	{ "lql.max_stages", LRS_CONFIG_TYPE_INT, "32", 2, 256, NULL,
	  "Most pipeline stages in one LQL query, sub-pipelines included", LRS_CONFIG_KEY_NONE },
	{ "lql.max_rows", LRS_CONFIG_TYPE_INT, "10000", 100, 1000000, NULL,
	  "Most rows any LQL stage may produce", LRS_CONFIG_KEY_NONE },
	{ "lql.max_model_rows", LRS_CONFIG_TYPE_INT, "20", 1, 1000, NULL,
	  "Most rows one model-backed LQL function (ai_*, decide_*) may send per stage", LRS_CONFIG_KEY_NONE },
	{ "lql.timeout_ms", LRS_CONFIG_TYPE_INT, "30000", 1000, 600000, NULL,
	  "Wall-clock limit for one LQL query", LRS_CONFIG_KEY_NONE },
	{ "lql.max_bytes", LRS_CONFIG_TYPE_INT, "268435456", 1048576, 4294967296, NULL,
	  "Memory budget of one LQL query: bytes its values may hold at once", LRS_CONFIG_KEY_NONE },

	/* saved */
	{ "saved.enabled", LRS_CONFIG_TYPE_BOOL, "true", 0, 0, NULL,
	  "Saved LQL queries and their RSS feeds (/saved, /feeds/NAME, /api/v1/saved, libresearch saved)", LRS_CONFIG_KEY_NONE },
	{ "saved.path", LRS_CONFIG_TYPE_STRING, "", 0, 0, NULL,
	  "The saved-queries file; empty uses $XDG_DATA_HOME/libresearch/saved.yaml", LRS_CONFIG_KEY_NONE },
	{ "saved.max_queries", LRS_CONFIG_TYPE_INT, "100", 1, 10000, NULL,
	  "Most saved queries", LRS_CONFIG_KEY_NONE },
	{ "saved.max_seen", LRS_CONFIG_TYPE_INT, "1000", 0, 100000, NULL,
	  "Rows remembered per saved query for its feed (first-seen dates); 0 keeps every row", LRS_CONFIG_KEY_NONE },
	{ "saved.allow_public", LRS_CONFIG_TYPE_BOOL, "false", 0, 0, NULL,
	  "Serve saved queries on a server.public instance (one list shared by every visitor)", LRS_CONFIG_KEY_NONE },
	{ "saved.research_min_interval", LRS_CONFIG_TYPE_INT, "21600", 0, 2592000, NULL,
	  "Seconds a saved research query's feed is served from its last run before it researches again; 0 every fetch",
	  LRS_CONFIG_KEY_NONE },

	/* rate_limit */
	{ "rate_limit.enabled", LRS_CONFIG_TYPE_BOOL, "false", 0, 0, NULL,
	  "Per-client rate limiting (always on when server.public is true)", LRS_CONFIG_KEY_NONE },
	{ "rate_limit.search_per_minute", LRS_CONFIG_TYPE_INT, "30", 1, 100000, NULL,
	  "Searches per client per minute (HTML)", LRS_CONFIG_KEY_RESTART },
	{ "rate_limit.api_per_minute", LRS_CONFIG_TYPE_INT, "60", 1, 100000, NULL,
	  "API requests per client per minute", LRS_CONFIG_KEY_RESTART },
	{ "rate_limit.query_per_minute", LRS_CONFIG_TYPE_INT, "10", 1, 100000, NULL,
	  "LQL queries per client per minute (/query and /api/v1/query)", LRS_CONFIG_KEY_RESTART },
	{ "rate_limit.proxy_per_minute", LRS_CONFIG_TYPE_INT, "600", 1, 100000, NULL,
	  "Image proxy requests per client per minute", LRS_CONFIG_KEY_RESTART },

	/* api */
	{ "api.enabled", LRS_CONFIG_TYPE_BOOL, "true", 0, 0, NULL,
	  "Serve the /api/v1 REST API", LRS_CONFIG_KEY_NONE },
	{ "api.tokens", LRS_CONFIG_TYPE_STRV, "", 0, 0, NULL,
	  "Bearer tokens accepted by the API", LRS_CONFIG_KEY_SECRET },
	{ "api.require_token", LRS_CONFIG_TYPE_BOOL, "false", 0, 0, NULL,
	  "Reject API requests without a valid bearer token", LRS_CONFIG_KEY_NONE },
	{ "api.cors_origins", LRS_CONFIG_TYPE_STRV, "", 0, 0, NULL,
	  "Origins allowed to call the API from a browser; \"*\" allows any", LRS_CONFIG_KEY_NONE },
	{ "api.searxng_compat", LRS_CONFIG_TYPE_BOOL, "true", 0, 0, NULL,
	  "Answer /search?format=json in the SearXNG shape", LRS_CONFIG_KEY_NONE },

	/* ui */
	{ "ui.title", LRS_CONFIG_TYPE_STRING, "libresearch", 0, 0, NULL,
	  "Instance name shown in the page title", LRS_CONFIG_KEY_NONE },
	{ "ui.theme", LRS_CONFIG_TYPE_STRING, "catppuccin-mocha", 0, 0, NULL,
	  "Default theme for visitors without a preference", LRS_CONFIG_KEY_NONE },
	{ "ui.accent", LRS_CONFIG_TYPE_CHOICE, "mauve", 0, 0, ACCENTS,
	  "Default accent colour (Catppuccin accent names)", LRS_CONFIG_KEY_NONE },
	{ "ui.open_in_new_tab", LRS_CONFIG_TYPE_BOOL, "false", 0, 0, NULL,
	  "Open results in a new tab by default", LRS_CONFIG_KEY_NONE },
	{ "ui.infinite_scroll", LRS_CONFIG_TYPE_BOOL, "true", 0, 0, NULL,
	  "Load the next page in place (htmx) instead of linking to it", LRS_CONFIG_KEY_NONE },
	{ "ui.image_proxy", LRS_CONFIG_TYPE_BOOL, "true", 0, 0, NULL,
	  "Load thumbnails through /proxy so third parties never see visitors", LRS_CONFIG_KEY_NONE },

	/* safe_fetch */
	{ "safe_fetch.max_bytes", LRS_CONFIG_TYPE_INT, "5242880", 1024, 104857600, NULL,
	  "Largest body /proxy and fetch will read", LRS_CONFIG_KEY_NONE },
	{ "safe_fetch.timeout_ms", LRS_CONFIG_TYPE_INT, "10000", 500, 120000, NULL,
	  "Timeout for fetch (page text)", LRS_CONFIG_KEY_NONE },
	{ "safe_fetch.media_timeout_ms", LRS_CONFIG_TYPE_INT, "5000", 500, 120000, NULL,
	  "Timeout for /proxy images; a slow image host must not hold a browser connection long", LRS_CONFIG_KEY_NONE },
	{ "safe_fetch.max_redirects", LRS_CONFIG_TYPE_INT, "5", 0, 20, NULL,
	  "Redirects followed (each hop is re-validated)", LRS_CONFIG_KEY_NONE },
	{ "safe_fetch.allow_private", LRS_CONFIG_TYPE_BOOL, "false", 0, 0, NULL,
	  "Allow fetching loopback/private/link-local addresses (never on a public instance)", LRS_CONFIG_KEY_NONE },

	/* extract */
	{ "extract.max_chars", LRS_CONFIG_TYPE_INT, "20000", 500, 1000000, NULL,
	  "Longest readable text returned by fetch", LRS_CONFIG_KEY_NONE },

	/* archive */
	{ "archive.links", LRS_CONFIG_TYPE_BOOL, "true", 0, 0, NULL,
	  "Show Wayback Machine and archive.today links under each result (visitors can turn them off)",
	  LRS_CONFIG_KEY_NONE },
	{ "archive.wayback_url", LRS_CONFIG_TYPE_STRING, "https://web.archive.org", 0, 0, NULL,
	  "Wayback Machine base URL, for result links and the archived copies fetch reads; empty disables both",
	  LRS_CONFIG_KEY_NONE },
	{ "archive.today_url", LRS_CONFIG_TYPE_STRING, "https://archive.ph", 0, 0, NULL,
	  "archive.today base URL for result links; empty hides that link", LRS_CONFIG_KEY_NONE },
	{ "archive.availability_url", LRS_CONFIG_TYPE_STRING, "https://archive.org/wayback/available", 0, 0, NULL,
	  "Wayback availability API fetch asks for the newest snapshot of a page", LRS_CONFIG_KEY_NONE },

	/* reader */
	{ "reader.enabled", LRS_CONFIG_TYPE_BOOL, "true", 0, 0, NULL,
	  "Read known sites into structured page_content (the /read view, libresearch read, LQL page_content)",
	  LRS_CONFIG_KEY_NONE },
	{ "reader.adapters", LRS_CONFIG_TYPE_STRV,
	  "mediawiki,stackexchange,forge,arxiv,man7,mdn,reddit,recipe", 0, 0, NULL,
	  "Site adapters in use, in match order (the generic one serves /read and read \"url\" for other pages)",
	  LRS_CONFIG_KEY_NONE },
	{ "reader.sites", LRS_CONFIG_TYPE_STRV, "", 0, 0, NULL,
	  "More sites for an adapter, as ADAPTER=HOST: mediawiki=wiki.example.org/w/api.php (API path), "
	  "gitlab=gitlab.example.org, forgejo=git.example.org, recipe=food.example.org, reddit, man7, mdn",
	  LRS_CONFIG_KEY_NONE },
	{ "reader.allow_public", LRS_CONFIG_TYPE_BOOL, "false", 0, 0, NULL,
	  "Let a public instance (server.public) read pages for visitors", LRS_CONFIG_KEY_NONE },
	{ "reader.max_pages", LRS_CONFIG_TYPE_INT, "5", 1, 50, NULL,
	  "Most result pages one LQL search reads to fill page_content (the first rows a site adapter knows)",
	  LRS_CONFIG_KEY_NONE },
	{ "reader.timeout_ms", LRS_CONFIG_TYPE_INT, "15000", 1000, 120000, NULL,
	  "Deadline for reading one page, every request it needs included", LRS_CONFIG_KEY_NONE },
	{ "reader.cache_ttl", LRS_CONFIG_TYPE_INT, "86400", 0, 2592000, NULL,
	  "Seconds a read page is kept in the cache (0 disables)", LRS_CONFIG_KEY_NONE },
	{ "reader.max_blocks", LRS_CONFIG_TYPE_INT, "800", 10, 100000, NULL,
	  "Most text blocks kept per page; longer pages are marked truncated", LRS_CONFIG_KEY_NONE },
	{ "reader.user_agent", LRS_CONFIG_TYPE_STRING, "", 0, 0, NULL,
	  "User-Agent the reader sends; empty sends libresearch's own (Wikimedia and Reddit ask for one)",
	  LRS_CONFIG_KEY_NONE },
	{ "reader.mediawiki_hosts", LRS_CONFIG_TYPE_STRV,
	  "wikipedia.org,wiktionary.org,wikibooks.org,wikivoyage.org,wikiquote.org,wikisource.org,"
	  "wikiversity.org,wikinews.org,mediawiki.org,wikidata.org,wiki.archlinux.org=/api.php,"
	  "wiki.gentoo.org=/api.php", 0, 0, NULL,
	  "MediaWiki sites, each HOST or HOST=API_PATH (default /w/api.php)", LRS_CONFIG_KEY_NONE },
	{ "reader.stackexchange_api", LRS_CONFIG_TYPE_STRING, "https://api.stackexchange.com/2.3", 0, 0, NULL,
	  "Stack Exchange API base URL", LRS_CONFIG_KEY_NONE },
	{ "reader.stackexchange_key", LRS_CONFIG_TYPE_STRING, "", 0, 0, NULL,
	  "Stack Exchange API key (raises the 300 requests/day quota to 10000)", LRS_CONFIG_KEY_SECRET },
	{ "reader.stackexchange_answers", LRS_CONFIG_TYPE_INT, "5", 1, 30, NULL,
	  "Most answers kept per question (accepted first, then by votes)", LRS_CONFIG_KEY_NONE },
	{ "reader.github_api", LRS_CONFIG_TYPE_STRING, "https://api.github.com", 0, 0, NULL,
	  "GitHub API base URL", LRS_CONFIG_KEY_NONE },
	{ "reader.arxiv_api", LRS_CONFIG_TYPE_STRING, "https://export.arxiv.org/api/query", 0, 0, NULL,
	  "arXiv API (Atom) URL", LRS_CONFIG_KEY_NONE },
	{ "reader.recipe_hosts", LRS_CONFIG_TYPE_STRV,
	  "allrecipes.com,seriouseats.com,bbcgoodfood.com,simplyrecipes.com,foodnetwork.com,budgetbytes.com,"
	  "kingarthurbaking.com,cooking.nytimes.com,bonappetit.com,epicurious.com,food.com,tasteofhome.com,"
	  "delish.com,thekitchn.com,food52.com,smittenkitchen.com,recipetineats.com,amazingribs.com,"
	  "heygrillhey.com,traeger.com,meatchurch.com,thepioneerwoman.com,eatingwell.com,myrecipes.com",
	  0, 0, NULL,
	  "Recipe sites the recipe adapter reads (schema.org Recipe data); /read tries it on any page",
	  LRS_CONFIG_KEY_NONE },
	{ "reader.reddit_comments", LRS_CONFIG_TYPE_INT, "50", 0, 500, NULL,
	  "Most Reddit comments kept per thread", LRS_CONFIG_KEY_NONE },
	{ "reader.reddit_depth", LRS_CONFIG_TYPE_INT, "3", 1, 10, NULL,
	  "Deepest Reddit reply level kept", LRS_CONFIG_KEY_NONE },
	{ "reader.issue_comments", LRS_CONFIG_TYPE_INT, "50", 0, 500, NULL,
	  "Most comments kept per forge issue or pull request", LRS_CONFIG_KEY_NONE },

	/* wiki */
	{ "wiki.engines", LRS_CONFIG_TYPE_STRV, "wikipedia", 0, 0, NULL,
	  "Engines the /wiki page searches, articles opening in the reader (web-category engine ids; empty turns "
	  "the page off)", LRS_CONFIG_KEY_NONE },

	/* privacy */
	{ "privacy.log_queries", LRS_CONFIG_TYPE_BOOL, "false", 0, 0, NULL,
	  "Log query text (off by default; only engine outcomes are logged)", LRS_CONFIG_KEY_NONE },

	/* plugins */
	{ "plugins.enabled", LRS_CONFIG_TYPE_BOOL, "true", 0, 0, NULL,
	  "Load GModule modules and crispy script plugins", LRS_CONFIG_KEY_RESTART },
	{ "plugins.dirs", LRS_CONFIG_TYPE_STRV, "", 0, 0, NULL,
	  "Extra directories searched for .so modules and .c script plugins", LRS_CONFIG_KEY_RESTART },
	{ "plugins.config_script", LRS_CONFIG_TYPE_STRING, "", 0, 0, NULL,
	  "C configuration script compiled with crispy; empty uses $XDG_CONFIG_HOME/libresearch/config.c if present", LRS_CONFIG_KEY_RESTART },
	{ "plugins.engine_dirs", LRS_CONFIG_TYPE_STRV, "", 0, 0, NULL,
	  "Extra directories of YAML engine definitions", LRS_CONFIG_KEY_NONE },
};

struct _LrsConfig
{
	GObject       parent_instance;

	GHashTable   *values;     /* path -> GVariant (only keys explicitly set) */
	YamlMapping  *sections;   /* section name -> merged mapping */
	GPtrArray    *sources;    /* loaded layer names, NULL terminated */
	GHashTable   *strv_cache; /* path -> shallow gchar** into a value */
};

G_DEFINE_FINAL_TYPE(LrsConfig, lrs_config, G_TYPE_OBJECT)

static GHashTable *default_cache = NULL; /* path -> GVariant, built once */

static void
lrs_config_finalize(GObject *object)
{
	LrsConfig *self = LRS_CONFIG(object);

	g_hash_table_unref(self->values);
	yaml_mapping_unref(self->sections);
	g_ptr_array_unref(self->sources);
	g_hash_table_unref(self->strv_cache);
	G_OBJECT_CLASS(lrs_config_parent_class)->finalize(object);
}

static void
lrs_config_class_init(LrsConfigClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = lrs_config_finalize;
}

static void
lrs_config_init(LrsConfig *self)
{
	self->values = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                      (GDestroyNotify)g_variant_unref);
	self->sections = yaml_mapping_new();
	self->sources = g_ptr_array_new_with_free_func(g_free);
	g_ptr_array_add(self->sources, NULL);
	self->strv_cache = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
}

/**
 * lrs_config_get_schema:
 * @n_keys: (out): number of entries
 *
 * Returns: (transfer none) (array length=n_keys): the schema table
 */
const LrsConfigKey *
lrs_config_get_schema(
	guint  *n_keys
){
	*n_keys = G_N_ELEMENTS(schema);
	return schema;
}

/**
 * lrs_config_lookup_key:
 * @path: a dotted key path
 *
 * Returns: (transfer none) (nullable): the schema entry, or %NULL
 */
const LrsConfigKey *
lrs_config_lookup_key(
	const gchar  *path
){
	guint i;

	for (i = 0; i < G_N_ELEMENTS(schema); i++) {
		if (g_strcmp0(schema[i].path, path) == 0)
			return &schema[i];
	}
	return NULL;
}

/* ------------------------------------------------------------------------ */
/* Text -> typed value                                                      */
/* ------------------------------------------------------------------------ */

static gboolean
parse_bool(
	const gchar  *text,
	gboolean     *out
){
	static const gchar * const yes[] = { "true", "yes", "on", "1", NULL };
	static const gchar * const no[] = { "false", "no", "off", "0", NULL };
	guint i;

	for (i = 0; yes[i] != NULL; i++) {
		if (g_ascii_strcasecmp(text, yes[i]) == 0) {
			*out = TRUE;
			return TRUE;
		}
	}
	for (i = 0; no[i] != NULL; i++) {
		if (g_ascii_strcasecmp(text, no[i]) == 0) {
			*out = FALSE;
			return TRUE;
		}
	}
	return FALSE;
}

/*
 * Converts the textual form of a value to a GVariant of the key's type,
 * enforcing bounds and choices. Lists are comma separated in text form
 * (the CLI --set syntax and the schema defaults). @source names the layer
 * for error messages.
 */
static GVariant *
value_from_text(
	const LrsConfigKey  *key,
	const gchar         *text,
	const gchar         *source,
	GError             **error
){
	gint64 n;
	gdouble d;
	gboolean b;
	gchar *end;

	switch (key->type) {
	case LRS_CONFIG_TYPE_STRING:
		return g_variant_ref_sink(g_variant_new_string(text));

	case LRS_CONFIG_TYPE_CHOICE: {
		g_auto(GStrv) choices = g_strsplit(key->choices, "|", -1);

		if (!g_strv_contains((const gchar * const *)choices, text)) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "%s: %s must be one of %s, not '%s'",
			            source, key->path, key->choices, text);
			return NULL;
		}
		return g_variant_ref_sink(g_variant_new_string(text));
	}

	case LRS_CONFIG_TYPE_INT:
		if (!g_ascii_string_to_signed(text, 10, key->min, key->max, &n, NULL)) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "%s: %s must be an integer between %" G_GINT64_FORMAT
			            " and %" G_GINT64_FORMAT ", not '%s'",
			            source, key->path, key->min, key->max, text);
			return NULL;
		}
		return g_variant_ref_sink(g_variant_new_int64(n));

	case LRS_CONFIG_TYPE_BOOL:
		if (!parse_bool(text, &b)) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "%s: %s must be true or false, not '%s'",
			            source, key->path, text);
			return NULL;
		}
		return g_variant_ref_sink(g_variant_new_boolean(b));

	case LRS_CONFIG_TYPE_DOUBLE:
		d = g_ascii_strtod(text, &end);
		if (end == text || *end != '\0') {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "%s: %s must be a number, not '%s'", source, key->path, text);
			return NULL;
		}
		return g_variant_ref_sink(g_variant_new_double(d));

	case LRS_CONFIG_TYPE_STRV: {
		g_auto(GStrv) parts = g_strsplit(text, ",", -1);
		g_autoptr(GPtrArray) items = g_ptr_array_new_with_free_func(g_free);
		guint i;

		for (i = 0; parts[i] != NULL; i++) {
			gchar *item = g_strstrip(g_strdup(parts[i]));

			if (item[0] == '\0') {
				g_free(item);
				continue;
			}
			g_ptr_array_add(items, item);
		}
		g_ptr_array_add(items, NULL);
		return g_variant_ref_sink(g_variant_new_strv(
			(const gchar * const *)items->pdata, -1));
	}

	default:
		g_assert_not_reached();
	}
	return NULL;
}

/* Builds the defaults table from the schema once per process. */
static GHashTable *
get_defaults(void)
{
	static gsize initialized = 0;

	if (g_once_init_enter(&initialized)) {
		guint i;

		default_cache = g_hash_table_new_full(g_str_hash, g_str_equal, NULL,
		                                      (GDestroyNotify)g_variant_unref);
		for (i = 0; i < G_N_ELEMENTS(schema); i++) {
			g_autoptr(GError) error = NULL;
			GVariant *value = value_from_text(&schema[i], schema[i].default_value,
			                                  "schema", &error);

			/* a broken built-in default is a programming error */
			g_assert_no_error(error);
			g_hash_table_insert(default_cache, (gpointer)schema[i].path, value);
		}
		g_once_init_leave(&initialized, 1);
	}
	return default_cache;
}

/**
 * lrs_config_new:
 *
 * Creates a configuration holding only the built-in defaults.
 *
 * Returns: (transfer full): a new #LrsConfig
 */
LrsConfig *
lrs_config_new(void)
{
	(void)get_defaults();
	return g_object_new(LRS_TYPE_CONFIG, NULL);
}

static void
copy_value(
	gpointer  key,
	gpointer  value,
	gpointer  user_data
){
	g_hash_table_insert((GHashTable *)user_data, g_strdup(key), g_variant_ref(value));
}

/**
 * lrs_config_copy:
 * @self: a #LrsConfig
 *
 * Deep-copies the effective configuration, so a reload can parse into a
 * candidate without touching the live object.
 *
 * Returns: (transfer full): the copy
 */
LrsConfig *
lrs_config_copy(
	LrsConfig  *self
){
	LrsConfig *copy;
	g_autoptr(YamlNode) node = NULL;
	g_autoptr(YamlNode) dup = NULL;
	guint i;

	g_return_val_if_fail(LRS_IS_CONFIG(self), NULL);

	copy = lrs_config_new();
	g_hash_table_foreach(self->values, copy_value, copy->values);
	node = yaml_node_new_mapping(self->sections);
	dup = yaml_node_copy(node);
	yaml_mapping_unref(copy->sections);
	copy->sections = yaml_mapping_ref(yaml_node_get_mapping(dup));
	g_ptr_array_set_size(copy->sources, 0);
	for (i = 0; i + 1 < self->sources->len; i++)
		g_ptr_array_add(copy->sources, g_strdup(g_ptr_array_index(self->sources, i)));
	g_ptr_array_add(copy->sources, NULL);
	return copy;
}

/* ------------------------------------------------------------------------ */
/* YAML layers                                                              */
/* ------------------------------------------------------------------------ */

static const gchar *
node_kind_name(
	YamlNode  *node
){
	switch (yaml_node_get_node_type(node)) {
	case YAML_NODE_MAPPING:  return "a mapping";
	case YAML_NODE_SEQUENCE: return "a list";
	case YAML_NODE_SCALAR:   return "a scalar";
	case YAML_NODE_NULL:     return "null";
	default:                 return "unknown";
	}
}

/*
 * Converts one YAML value node to a typed value for @key. Lists must be
 * YAML sequences of scalars; everything else must be a scalar. A null node
 * (an empty "key:") resets the key to its default and is reported through
 * @out_reset.
 */
static GVariant *
value_from_node(
	const LrsConfigKey  *key,
	YamlNode            *node,
	const gchar         *source,
	gboolean            *out_reset,
	GError             **error
){
	*out_reset = FALSE;

	if (yaml_node_get_node_type(node) == YAML_NODE_NULL) {
		*out_reset = TRUE;
		return NULL;
	}

	if (key->type == LRS_CONFIG_TYPE_STRV) {
		YamlSequence *seq;
		g_autoptr(GPtrArray) items = NULL;
		guint i;

		if (yaml_node_get_node_type(node) != YAML_NODE_SEQUENCE) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "%s: %s must be a list, not %s",
			            source, key->path, node_kind_name(node));
			return NULL;
		}
		seq = yaml_node_get_sequence(node);
		items = g_ptr_array_new();
		for (i = 0; i < yaml_sequence_get_length(seq); i++) {
			YamlNode *item = yaml_sequence_get_element(seq, i);

			if (yaml_node_get_node_type(item) != YAML_NODE_SCALAR) {
				g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
				            "%s: %s[%u] must be a string, not %s",
				            source, key->path, i, node_kind_name(item));
				return NULL;
			}
			g_ptr_array_add(items, (gpointer)yaml_node_get_scalar(item));
		}
		g_ptr_array_add(items, NULL);
		return g_variant_ref_sink(g_variant_new_strv(
			(const gchar * const *)items->pdata, -1));
	}

	if (yaml_node_get_node_type(node) != YAML_NODE_SCALAR) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
		            "%s: %s must be a scalar, not %s",
		            source, key->path, node_kind_name(node));
		return NULL;
	}
	return value_from_text(key, yaml_node_get_scalar(node), source, error);
}

/*
 * Recursively merges @src into @dst: nested mappings merge member by
 * member, any other value replaces. Values are deep-copied so the layers
 * never share nodes with the parser that produced them.
 */
static void
merge_mapping(
	YamlMapping  *dst,
	YamlMapping  *src
){
	guint i;

	for (i = 0; i < yaml_mapping_get_size(src); i++) {
		const gchar *name = yaml_mapping_get_key(src, i);
		YamlNode *value = yaml_mapping_get_value(src, i);
		YamlNode *existing = yaml_mapping_get_member(dst, name);

		if (existing != NULL &&
		    yaml_node_get_node_type(existing) == YAML_NODE_MAPPING &&
		    yaml_node_get_node_type(value) == YAML_NODE_MAPPING) {
			merge_mapping(yaml_node_get_mapping(existing), yaml_node_get_mapping(value));
		} else {
			g_autoptr(YamlNode) copy = yaml_node_copy(value);

			yaml_mapping_set_member(dst, name, copy);
		}
	}
}

/*
 * Validates and applies one parsed layer. Everything is validated into a
 * staging table first so a layer with an error changes nothing.
 */
static gboolean
apply_root(
	LrsConfig    *self,
	YamlNode     *root,
	const gchar  *source,
	GError      **error
){
	g_autoptr(GHashTable) staged = NULL;
	g_autoptr(GPtrArray) resets = NULL;
	YamlMapping *top;
	GHashTableIter iter;
	gpointer key;
	gpointer value;
	guint i;
	guint j;

	if (root == NULL || yaml_node_get_node_type(root) == YAML_NODE_NULL)
		return TRUE; /* an empty file is a valid, empty layer */
	if (yaml_node_get_node_type(root) != YAML_NODE_MAPPING) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
		            "%s: the top level must be a mapping, not %s",
		            source, node_kind_name(root));
		return FALSE;
	}

	staged = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                               (GDestroyNotify)g_variant_unref);
	resets = g_ptr_array_new_with_free_func(g_free);
	top = yaml_node_get_mapping(root);

	for (i = 0; i < yaml_mapping_get_size(top); i++) {
		const gchar *section = yaml_mapping_get_key(top, i);
		YamlNode *section_node = yaml_mapping_get_value(top, i);
		YamlMapping *members;
		gboolean known_section;

		if (g_strv_contains(map_sections, section)) {
			YamlNodeType kind = yaml_node_get_node_type(section_node);
			gboolean want_list = g_strcmp0(section, "bangs") == 0;

			if (kind == YAML_NODE_NULL)
				continue;
			if ((want_list && kind != YAML_NODE_SEQUENCE) ||
			    (!want_list && kind != YAML_NODE_MAPPING)) {
				g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
				            "%s: '%s' must be %s, not %s", source, section,
				            want_list ? "a list" : "a mapping",
				            node_kind_name(section_node));
				return FALSE;
			}
			continue; /* merged after validation succeeds */
		}

		known_section = FALSE;
		for (j = 0; j < G_N_ELEMENTS(schema); j++) {
			gsize len = strlen(section);

			if (strncmp(schema[j].path, section, len) == 0 && schema[j].path[len] == '.') {
				known_section = TRUE;
				break;
			}
		}
		if (!known_section) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "%s: unknown section '%s'", source, section);
			return FALSE;
		}
		if (yaml_node_get_node_type(section_node) == YAML_NODE_NULL)
			continue;
		if (yaml_node_get_node_type(section_node) != YAML_NODE_MAPPING) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "%s: section '%s' must be a mapping, not %s",
			            source, section, node_kind_name(section_node));
			return FALSE;
		}

		members = yaml_node_get_mapping(section_node);
		for (j = 0; j < yaml_mapping_get_size(members); j++) {
			g_autofree gchar *path = g_strconcat(section, ".",
			                                     yaml_mapping_get_key(members, j), NULL);
			const LrsConfigKey *k = lrs_config_lookup_key(path);
			GVariant *v;
			gboolean reset;

			if (k == NULL) {
				YamlNode *member = yaml_mapping_get_value(members, j);

				/* an indented block under a strict section is almost always a
				 * free-form section (modules:, engines:, ...) whose header line
				 * was left commented out, so YAML nested it here */
				if (member != NULL && yaml_node_get_node_type(member) == YAML_NODE_MAPPING)
					g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
					            "%s: unknown key '%s': this block landed inside '%s:'; is the section "
					            "line above it (e.g. 'modules:' for modules.%s) still commented out?",
					            source, path, section, (const gchar *)yaml_mapping_get_key(members, j));
				else
					g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
					            "%s: unknown key '%s'", source, path);
				return FALSE;
			}
			v = value_from_node(k, yaml_mapping_get_value(members, j), source, &reset, error);
			if (v == NULL && !reset)
				return FALSE;
			if (reset)
				g_ptr_array_add(resets, g_strdup(path));
			else
				g_hash_table_replace(staged, g_steal_pointer(&path), v);
		}
	}

	/* the layer is valid: commit */
	g_hash_table_remove_all(self->strv_cache);
	for (i = 0; i < resets->len; i++)
		g_hash_table_remove(self->values, g_ptr_array_index(resets, i));
	g_hash_table_iter_init(&iter, staged);
	while (g_hash_table_iter_next(&iter, &key, &value)) {
		g_hash_table_replace(self->values, g_strdup(key), g_variant_ref(value));
	}
	for (i = 0; i < yaml_mapping_get_size(top); i++) {
		const gchar *section = yaml_mapping_get_key(top, i);
		YamlNode *section_node = yaml_mapping_get_value(top, i);

		if (!g_strv_contains(map_sections, section) ||
		    yaml_node_get_node_type(section_node) == YAML_NODE_NULL)
			continue;
		if (yaml_node_get_node_type(section_node) == YAML_NODE_MAPPING) {
			YamlNode *existing = yaml_mapping_get_member(self->sections, section);

			if (existing == NULL) {
				g_autoptr(YamlMapping) fresh = yaml_mapping_new();

				yaml_mapping_set_mapping_member(self->sections, section, fresh);
				existing = yaml_mapping_get_member(self->sections, section);
			}
			merge_mapping(yaml_node_get_mapping(existing),
			              yaml_node_get_mapping(section_node));
		} else {
			g_autoptr(YamlNode) copy = yaml_node_copy(section_node);

			yaml_mapping_set_member(self->sections, section, copy);
		}
	}

	g_ptr_array_remove_index(self->sources, self->sources->len - 1);
	g_ptr_array_add(self->sources, g_strdup(source));
	g_ptr_array_add(self->sources, NULL);
	return TRUE;
}

/**
 * lrs_config_load_data:
 * @self: a #LrsConfig
 * @data: YAML text
 * @length: length of @data, or -1 if NUL-terminated
 * @source_name: name used in error messages and the source list
 * @error: return location for a #GError
 *
 * Merges one YAML layer over the current values. Unknown sections and
 * keys, wrong node kinds, out-of-range numbers and invalid choices are
 * errors; on error nothing from this layer is applied.
 *
 * Returns: %TRUE on success
 */
gboolean
lrs_config_load_data(
	LrsConfig    *self,
	const gchar  *data,
	gssize        length,
	const gchar  *source_name,
	GError      **error
){
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(GError) local = NULL;

	g_return_val_if_fail(LRS_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(data != NULL, FALSE);

	parser = yaml_parser_new();
	if (!yaml_parser_load_from_data(parser, data, length, &local)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "%s: %s",
		            source_name, local->message);
		return FALSE;
	}
	return apply_root(self, yaml_parser_get_root(parser), source_name, error);
}

/**
 * lrs_config_load_file:
 * @self: a #LrsConfig
 * @path: a YAML file
 * @error: return location for a #GError
 *
 * Merges the file as a layer; see lrs_config_load_data().
 *
 * Returns: %TRUE on success
 */
gboolean
lrs_config_load_file(
	LrsConfig    *self,
	const gchar  *path,
	GError      **error
){
	g_autofree gchar *contents = NULL;
	gsize length;
	g_autoptr(GError) local = NULL;

	g_return_val_if_fail(LRS_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(path != NULL, FALSE);

	if (!g_file_get_contents(path, &contents, &length, &local)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "cannot read %s: %s",
		            path, local->message);
		return FALSE;
	}
	return lrs_config_load_data(self, contents, (gssize)length, path, error);
}

/**
 * lrs_config_get_user_dir:
 *
 * Returns: (transfer full): $XDG_CONFIG_HOME/libresearch
 */
gchar *
lrs_config_get_user_dir(void)
{
	return g_build_filename(g_get_user_config_dir(), "libresearch", NULL);
}

/**
 * lrs_config_load_layers:
 * @self: a #LrsConfig
 * @explicit_path: (nullable): a file given with --config
 * @error: return location for a #GError
 *
 * Applies the file layers in precedence order. Without @explicit_path the
 * system file (SYSCONFDIR/libresearch/config.yaml) and then the user file
 * ($XDG_CONFIG_HOME/libresearch/config.yaml) are merged when present. An
 * explicit path replaces that discovery entirely so a run is reproducible
 * regardless of what is installed; a missing explicit file is an error.
 * The environment variable LIBRESEARCH_CONFIG acts as an explicit path.
 *
 * Returns: %TRUE on success
 */
gboolean
lrs_config_load_layers(
	LrsConfig    *self,
	const gchar  *explicit_path,
	GError      **error
){
	g_autofree gchar *system_path = NULL;
	g_autofree gchar *user_dir = NULL;
	g_autofree gchar *user_path = NULL;
	const gchar *env;

	g_return_val_if_fail(LRS_IS_CONFIG(self), FALSE);

	env = g_getenv("LIBRESEARCH_CONFIG");
	if (explicit_path == NULL && env != NULL && env[0] != '\0')
		explicit_path = env;
	if (explicit_path != NULL)
		return lrs_config_load_file(self, explicit_path, error);

	system_path = g_build_filename(LRS_SYSCONFDIR, "libresearch", "config.yaml", NULL);
	if (g_file_test(system_path, G_FILE_TEST_IS_REGULAR) &&
	    !lrs_config_load_file(self, system_path, error))
		return FALSE;

	user_dir = lrs_config_get_user_dir();
	user_path = g_build_filename(user_dir, "config.yaml", NULL);
	if (g_file_test(user_path, G_FILE_TEST_IS_REGULAR) &&
	    !lrs_config_load_file(self, user_path, error))
		return FALSE;
	return TRUE;
}

/**
 * lrs_config_set_from_string:
 * @self: a #LrsConfig
 * @path: a schema key path
 * @value: the value in text form (lists comma separated)
 * @error: return location for a #GError
 *
 * Sets one key from its text form, as given to --set.
 *
 * Returns: %TRUE on success
 */
gboolean
lrs_config_set_from_string(
	LrsConfig    *self,
	const gchar  *path,
	const gchar  *value,
	GError      **error
){
	const LrsConfigKey *key;
	GVariant *v;

	g_return_val_if_fail(LRS_IS_CONFIG(self), FALSE);

	key = lrs_config_lookup_key(path);
	if (key == NULL) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "unknown key '%s'", path);
		return FALSE;
	}
	v = value_from_text(key, value != NULL ? value : "", "--set", error);
	if (v == NULL)
		return FALSE;
	g_hash_table_remove_all(self->strv_cache);
	g_hash_table_replace(self->values, g_strdup(path), v);
	return TRUE;
}

/**
 * lrs_config_apply_overrides:
 * @self: a #LrsConfig
 * @assignments: (nullable) (array zero-terminated=1): "key=value" strings
 * @error: return location for a #GError
 *
 * Applies command-line overrides, the highest-precedence layer. All
 * assignments are validated before any is applied.
 *
 * Returns: %TRUE on success
 */
gboolean
lrs_config_apply_overrides(
	LrsConfig            *self,
	const gchar * const  *assignments,
	GError              **error
){
	g_autoptr(LrsConfig) staged = NULL;
	guint i;

	g_return_val_if_fail(LRS_IS_CONFIG(self), FALSE);

	if (assignments == NULL)
		return TRUE;

	staged = lrs_config_new();
	for (i = 0; assignments[i] != NULL; i++) {
		const gchar *eq = strchr(assignments[i], '=');
		g_autofree gchar *path = NULL;

		if (eq == NULL) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "--set expects key=value, got '%s'", assignments[i]);
			return FALSE;
		}
		path = g_strstrip(g_strndup(assignments[i], (gsize)(eq - assignments[i])));
		if (!lrs_config_set_from_string(staged, path, eq + 1, error))
			return FALSE;
	}
	g_hash_table_remove_all(self->strv_cache);
	g_hash_table_foreach(staged->values, copy_value, self->values);
	return TRUE;
}

/* ------------------------------------------------------------------------ */
/* Accessors                                                                */
/* ------------------------------------------------------------------------ */

static GVariant *
lookup_value(
	LrsConfig           *self,
	const gchar         *path,
	const GVariantType  *expected
){
	GVariant *value;

	value = g_hash_table_lookup(self->values, path);
	if (value == NULL)
		value = g_hash_table_lookup(get_defaults(), path);
	if (value == NULL) {
		g_critical("lrs_config: unknown key '%s'", path);
		return NULL;
	}
	if (!g_variant_is_of_type(value, expected)) {
		g_critical("lrs_config: key '%s' read with the wrong type", path);
		return NULL;
	}
	return value;
}

/**
 * lrs_config_get_string:
 * @self: a #LrsConfig
 * @path: a string or choice key
 *
 * Returns: (transfer none): the effective value
 */
const gchar *
lrs_config_get_string(
	LrsConfig    *self,
	const gchar  *path
){
	GVariant *v;

	g_return_val_if_fail(LRS_IS_CONFIG(self), "");
	v = lookup_value(self, path, G_VARIANT_TYPE_STRING);
	return v != NULL ? g_variant_get_string(v, NULL) : "";
}

/**
 * lrs_config_get_int:
 * @self: a #LrsConfig
 * @path: an integer key
 *
 * Returns: the effective value
 */
gint64
lrs_config_get_int(
	LrsConfig    *self,
	const gchar  *path
){
	GVariant *v;

	g_return_val_if_fail(LRS_IS_CONFIG(self), 0);
	v = lookup_value(self, path, G_VARIANT_TYPE_INT64);
	return v != NULL ? g_variant_get_int64(v) : 0;
}

/**
 * lrs_config_get_bool:
 * @self: a #LrsConfig
 * @path: a boolean key
 *
 * Returns: the effective value
 */
gboolean
lrs_config_get_bool(
	LrsConfig    *self,
	const gchar  *path
){
	GVariant *v;

	g_return_val_if_fail(LRS_IS_CONFIG(self), FALSE);
	v = lookup_value(self, path, G_VARIANT_TYPE_BOOLEAN);
	return v != NULL ? g_variant_get_boolean(v) : FALSE;
}

/**
 * lrs_config_get_double:
 * @self: a #LrsConfig
 * @path: a double key
 *
 * Returns: the effective value
 */
gdouble
lrs_config_get_double(
	LrsConfig    *self,
	const gchar  *path
){
	GVariant *v;

	g_return_val_if_fail(LRS_IS_CONFIG(self), 0.0);
	v = lookup_value(self, path, G_VARIANT_TYPE_DOUBLE);
	return v != NULL ? g_variant_get_double(v) : 0.0;
}

/**
 * lrs_config_get_strv:
 * @self: a #LrsConfig
 * @path: a list key
 *
 * Returns: (transfer none) (array zero-terminated=1): the effective list,
 *   valid until the key is next changed
 */
const gchar * const *
lrs_config_get_strv(
	LrsConfig    *self,
	const gchar  *path
){
	static const gchar * const empty[] = { NULL };
	GVariant *v;

	g_return_val_if_fail(LRS_IS_CONFIG(self), empty);
	v = lookup_value(self, path, G_VARIANT_TYPE_STRING_ARRAY);
	if (v == NULL)
		return empty;
	/*
	 * g_variant_get_strv() returns a shallow array pointing into the
	 * variant; keep it in a side table so callers get a borrowed array.
	 * Every mutation of the values table clears the side table.
	 */
	{
		const gchar **strv = g_hash_table_lookup(self->strv_cache, path);

		if (strv == NULL) {
			strv = g_variant_get_strv(v, NULL);
			g_hash_table_insert(self->strv_cache, g_strdup(path), strv);
		}
		return strv;
	}
}

static void
set_value(
	LrsConfig    *self,
	const gchar  *path,
	GVariant     *value
){
	const LrsConfigKey *key = lrs_config_lookup_key(path);

	if (key == NULL) {
		g_critical("lrs_config: unknown key '%s'", path);
		g_variant_unref(value);
		return;
	}
	g_hash_table_remove_all(self->strv_cache);
	g_hash_table_replace(self->values, g_strdup(path), value);
}

/**
 * lrs_config_set_string:
 * @self: a #LrsConfig
 * @path: a string or choice key
 * @value: the new value
 *
 * Sets a value from code (e.g. a crispy config.c script). Choices are
 * validated; an invalid choice is reported and ignored.
 */
void
lrs_config_set_string(
	LrsConfig    *self,
	const gchar  *path,
	const gchar  *value
){
	g_autoptr(GError) error = NULL;
	const LrsConfigKey *key;
	GVariant *v;

	g_return_if_fail(LRS_IS_CONFIG(self));
	key = lrs_config_lookup_key(path);
	if (key == NULL || (key->type != LRS_CONFIG_TYPE_STRING &&
	                    key->type != LRS_CONFIG_TYPE_CHOICE)) {
		g_critical("lrs_config_set_string: '%s' is not a string key", path);
		return;
	}
	v = value_from_text(key, value != NULL ? value : "", "code", &error);
	if (v == NULL) {
		g_warning("%s", error->message);
		return;
	}
	set_value(self, path, v);
}

/**
 * lrs_config_set_int:
 * @self: a #LrsConfig
 * @path: an integer key
 * @value: the new value; out-of-range values are clamped
 *
 * Sets an integer from code.
 */
void
lrs_config_set_int(
	LrsConfig    *self,
	const gchar  *path,
	gint64        value
){
	const LrsConfigKey *key;

	g_return_if_fail(LRS_IS_CONFIG(self));
	key = lrs_config_lookup_key(path);
	if (key == NULL || key->type != LRS_CONFIG_TYPE_INT) {
		g_critical("lrs_config_set_int: '%s' is not an integer key", path);
		return;
	}
	value = CLAMP(value, key->min, key->max);
	set_value(self, path, g_variant_ref_sink(g_variant_new_int64(value)));
}

/**
 * lrs_config_set_bool:
 * @self: a #LrsConfig
 * @path: a boolean key
 * @value: the new value
 *
 * Sets a boolean from code.
 */
void
lrs_config_set_bool(
	LrsConfig    *self,
	const gchar  *path,
	gboolean      value
){
	const LrsConfigKey *key;

	g_return_if_fail(LRS_IS_CONFIG(self));
	key = lrs_config_lookup_key(path);
	if (key == NULL || key->type != LRS_CONFIG_TYPE_BOOL) {
		g_critical("lrs_config_set_bool: '%s' is not a boolean key", path);
		return;
	}
	set_value(self, path, g_variant_ref_sink(g_variant_new_boolean(value != FALSE)));
}

/**
 * lrs_config_set_strv:
 * @self: a #LrsConfig
 * @path: a list key
 * @value: (array zero-terminated=1): the new list
 *
 * Sets a list from code.
 */
void
lrs_config_set_strv(
	LrsConfig            *self,
	const gchar          *path,
	const gchar * const  *value
){
	static const gchar * const empty[] = { NULL };
	const LrsConfigKey *key;

	g_return_if_fail(LRS_IS_CONFIG(self));
	key = lrs_config_lookup_key(path);
	if (key == NULL || key->type != LRS_CONFIG_TYPE_STRV) {
		g_critical("lrs_config_set_strv: '%s' is not a list key", path);
		return;
	}
	set_value(self, path, g_variant_ref_sink(
		g_variant_new_strv(value != NULL ? value : empty, -1)));
}

/**
 * lrs_config_is_set:
 * @self: a #LrsConfig
 * @path: a key path
 *
 * Returns: %TRUE if some layer set @path explicitly (as opposed to the
 *   built-in default)
 */
gboolean
lrs_config_is_set(
	LrsConfig    *self,
	const gchar  *path
){
	g_return_val_if_fail(LRS_IS_CONFIG(self), FALSE);
	return g_hash_table_contains(self->values, path);
}

/**
 * lrs_config_get_section: (skip)
 * @self: a #LrsConfig
 * @section: "engines", "modules" or "lenses"
 *
 * Returns: (transfer none) (nullable): the merged mapping, or %NULL
 */
YamlMapping *
lrs_config_get_section(
	LrsConfig    *self,
	const gchar  *section
){
	YamlNode *node;

	g_return_val_if_fail(LRS_IS_CONFIG(self), NULL);
	node = yaml_mapping_get_member(self->sections, section);
	if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_MAPPING)
		return NULL;
	return yaml_node_get_mapping(node);
}

/**
 * lrs_config_get_section_node: (skip)
 * @self: a #LrsConfig
 * @section: a free-form section name ("bangs" is a list)
 *
 * Returns: (transfer none) (nullable): the merged section node
 */
YamlNode *
lrs_config_get_section_node(
	LrsConfig    *self,
	const gchar  *section
){
	g_return_val_if_fail(LRS_IS_CONFIG(self), NULL);
	return yaml_mapping_get_member(self->sections, section);
}

static YamlMapping *
get_child_mapping(
	LrsConfig    *self,
	const gchar  *section,
	const gchar  *name
){
	YamlMapping *parent = lrs_config_get_section(self, section);
	YamlNode *node;

	if (parent == NULL)
		return NULL;
	node = yaml_mapping_get_member(parent, name);
	if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_MAPPING)
		return NULL;
	return yaml_node_get_mapping(node);
}

/**
 * lrs_config_get_engine_config: (skip)
 * @self: a #LrsConfig
 * @engine_id: an engine id
 *
 * Returns: (transfer none) (nullable): the engines.<id> mapping
 */
YamlMapping *
lrs_config_get_engine_config(
	LrsConfig    *self,
	const gchar  *engine_id
){
	g_return_val_if_fail(LRS_IS_CONFIG(self), NULL);
	return get_child_mapping(self, "engines", engine_id);
}

/**
 * lrs_config_get_module_config: (skip)
 * @self: a #LrsConfig
 * @module_name: a module name
 *
 * Returns: (transfer none) (nullable): the modules.<name> mapping
 */
YamlMapping *
lrs_config_get_module_config(
	LrsConfig    *self,
	const gchar  *module_name
){
	g_return_val_if_fail(LRS_IS_CONFIG(self), NULL);
	return get_child_mapping(self, "modules", module_name);
}

/**
 * lrs_config_get_sources:
 * @self: a #LrsConfig
 *
 * Returns: (transfer none) (array zero-terminated=1): the loaded layers,
 *   lowest precedence first
 */
const gchar * const *
lrs_config_get_sources(
	LrsConfig  *self
){
	g_return_val_if_fail(LRS_IS_CONFIG(self), NULL);
	return (const gchar * const *)self->sources->pdata;
}

/**
 * lrs_config_get_cache_dir:
 * @self: a #LrsConfig
 *
 * Returns: (transfer full): cache.dir, or $XDG_CACHE_HOME/libresearch
 */
gchar *
lrs_config_get_cache_dir(
	LrsConfig  *self
){
	const gchar *dir;

	g_return_val_if_fail(LRS_IS_CONFIG(self), NULL);
	dir = lrs_config_get_string(self, "cache.dir");
	if (dir[0] != '\0')
		return g_strdup(dir);
	return g_build_filename(g_get_user_cache_dir(), "libresearch", NULL);
}

/* ------------------------------------------------------------------------ */
/* Output                                                                   */
/* ------------------------------------------------------------------------ */

/* YAML-quotes a scalar when it would otherwise be misread. */
static void
append_scalar(
	GString      *out,
	const gchar  *text
){
	gboolean plain;
	const gchar *p;

	plain = text[0] != '\0';
	for (p = text; *p != '\0' && plain; p++) {
		if (!g_ascii_isalnum(*p) && strchr("-_./:@+", *p) == NULL)
			plain = FALSE;
	}
	if (plain && (g_ascii_strcasecmp(text, "true") == 0 || g_ascii_strcasecmp(text, "false") == 0 ||
	              g_ascii_strcasecmp(text, "null") == 0 || g_ascii_strcasecmp(text, "yes") == 0 ||
	              g_ascii_strcasecmp(text, "no") == 0 || text[0] == '-' || text[0] == ':'))
		plain = FALSE;
	if (plain) {
		g_string_append(out, text);
		return;
	}
	g_string_append_c(out, '"');
	for (p = text; *p != '\0'; p++) {
		if (*p == '"' || *p == '\\')
			g_string_append_c(out, '\\');
		g_string_append_c(out, *p);
	}
	g_string_append_c(out, '"');
}

static void
append_value(
	GString             *out,
	const LrsConfigKey  *key,
	GVariant            *value,
	gboolean             redact
){
	if (redact && (key->flags & LRS_CONFIG_KEY_SECRET)) {
		gboolean empty = FALSE;

		if (g_variant_is_of_type(value, G_VARIANT_TYPE_STRING))
			empty = g_variant_get_string(value, NULL)[0] == '\0';
		else if (g_variant_is_of_type(value, G_VARIANT_TYPE_STRING_ARRAY))
			empty = g_variant_n_children(value) == 0;
		g_string_append(out, empty ? (key->type == LRS_CONFIG_TYPE_STRV ? "[]" : "\"\"")
		                           : "\"<redacted>\"");
		return;
	}
	switch (key->type) {
	case LRS_CONFIG_TYPE_STRING:
	case LRS_CONFIG_TYPE_CHOICE:
		append_scalar(out, g_variant_get_string(value, NULL));
		break;
	case LRS_CONFIG_TYPE_INT:
		g_string_append_printf(out, "%" G_GINT64_FORMAT, g_variant_get_int64(value));
		break;
	case LRS_CONFIG_TYPE_BOOL:
		g_string_append(out, g_variant_get_boolean(value) ? "true" : "false");
		break;
	case LRS_CONFIG_TYPE_DOUBLE: {
		gchar buf[G_ASCII_DTOSTR_BUF_SIZE];

		g_string_append(out, g_ascii_dtostr(buf, sizeof buf, g_variant_get_double(value)));
		break;
	}
	case LRS_CONFIG_TYPE_STRV: {
		gsize i;
		gsize n = g_variant_n_children(value);

		g_string_append_c(out, '[');
		for (i = 0; i < n; i++) {
			const gchar *item;

			g_variant_get_child(value, i, "&s", &item);
			if (i > 0)
				g_string_append(out, ", ");
			append_scalar(out, item);
		}
		g_string_append_c(out, ']');
		break;
	}
	default:
		g_assert_not_reached();
	}
}

/*
 * Writes the schema keys as nested YAML, grouping by section in schema
 * order. @with_help adds each key's description as a comment.
 */
static void
append_schema_yaml(
	GString    *out,
	LrsConfig  *config,
	gboolean    with_help,
	gboolean    redact
){
	g_autofree gchar *section = NULL;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(schema); i++) {
		const LrsConfigKey *key = &schema[i];
		const gchar *dot = strchr(key->path, '.');
		GVariant *value;

		if (section == NULL || strncmp(section, key->path, (gsize)(dot - key->path)) != 0 ||
		    section[dot - key->path] != '\0') {
			g_free(section);
			section = g_strndup(key->path, (gsize)(dot - key->path));
			g_string_append_printf(out, "%s%s:\n",
			                       out->len > 0 && !g_str_has_suffix(out->str, "\n\n") ? "\n" : "",
			                       section);
		}
		if (with_help) {
			g_string_append_printf(out, "  # %s", key->help);
			if (key->type == LRS_CONFIG_TYPE_CHOICE)
				g_string_append_printf(out, " (%s)", key->choices);
			if (key->flags & LRS_CONFIG_KEY_RESTART)
				g_string_append(out, " [restart]");
			g_string_append_c(out, '\n');
		}
		value = config != NULL ? lookup_value(config, key->path, G_VARIANT_TYPE_ANY)
		                       : g_hash_table_lookup(get_defaults(), key->path);
		g_string_append_printf(out, "  %s: ", dot + 1);
		append_value(out, key, value, redact);
		g_string_append_c(out, '\n');
	}
}

/*
 * Free-form sections (engines, modules...) are not in the schema, so their
 * secrets are found by name: any non-empty scalar under one of these keys,
 * at any depth, is replaced. token_file/token_env name where a secret is,
 * not the secret, and are left alone.
 */
static const gchar * const secret_member_names[] = {
	"token", "api_key", "password", "secret", NULL
};

static void
redact_node(
	YamlNode  *node
){
	guint i;

	if (yaml_node_get_node_type(node) == YAML_NODE_MAPPING) {
		YamlMapping *map = yaml_node_get_mapping(node);

		for (i = 0; i < yaml_mapping_get_size(map); i++) {
			const gchar *key = yaml_mapping_get_key(map, i);
			YamlNode *value = yaml_mapping_get_value(map, i);

			if (g_strv_contains(secret_member_names, key) &&
			    yaml_node_get_node_type(value) == YAML_NODE_SCALAR) {
				const gchar *text = yaml_mapping_get_string_member(map, key);

				if (text != NULL && text[0] != '\0')
					yaml_mapping_set_string_member(map, key, "<redacted>");
			} else {
				redact_node(value);
			}
		}
	} else if (yaml_node_get_node_type(node) == YAML_NODE_SEQUENCE) {
		YamlSequence *seq = yaml_node_get_sequence(node);

		for (i = 0; i < yaml_sequence_get_length(seq); i++)
			redact_node(yaml_sequence_get_element(seq, i));
	}
}

/**
 * lrs_config_dump:
 * @self: a #LrsConfig
 * @redact: replace secret values with "<redacted>"
 *
 * Renders the effective configuration as YAML, including the merged
 * free-form sections.
 *
 * Returns: (transfer full): YAML text
 */
gchar *
lrs_config_dump(
	LrsConfig  *self,
	gboolean    redact
){
	g_autoptr(GString) out = NULL;
	guint i;

	g_return_val_if_fail(LRS_IS_CONFIG(self), NULL);

	out = g_string_new("# effective libresearch configuration\n# sources:");
	if (self->sources->len <= 1)
		g_string_append(out, " (built-in defaults only)");
	for (i = 0; i + 1 < self->sources->len; i++)
		g_string_append_printf(out, " %s", (const gchar *)g_ptr_array_index(self->sources, i));
	g_string_append(out, "\n\n");
	append_schema_yaml(out, self, FALSE, redact);

	if (yaml_mapping_get_size(self->sections) > 0) {
		g_autoptr(YamlGenerator) gen = yaml_generator_new();
		g_autoptr(YamlNode) root = yaml_node_new_mapping(self->sections);
		g_autoptr(YamlNode) copy = NULL;
		g_autofree gchar *text = NULL;

		if (redact) {
			copy = yaml_node_copy(root);
			redact_node(copy);
		}
		yaml_generator_set_root(gen, copy != NULL ? copy : root);
		text = yaml_generator_to_data(gen, NULL, NULL);
		if (text != NULL) {
			g_string_append_c(out, '\n');
			g_string_append(out, g_str_has_prefix(text, "---\n") ? text + 4 : text);
		}
	}
	return g_string_free(g_steal_pointer(&out), FALSE);
}

/**
 * lrs_config_diff_restart_keys:
 * @old_config: the live configuration
 * @new_config: a candidate configuration
 *
 * Lists keys flagged %LRS_CONFIG_KEY_RESTART whose effective value
 * differs, so a reload can report what it could not apply live.
 *
 * Returns: (transfer full): the differing key paths
 */
GStrv
lrs_config_diff_restart_keys(
	LrsConfig  *old_config,
	LrsConfig  *new_config
){
	GPtrArray *out;
	guint i;

	out = g_ptr_array_new();
	for (i = 0; i < G_N_ELEMENTS(schema); i++) {
		GVariant *a;
		GVariant *b;

		if (!(schema[i].flags & LRS_CONFIG_KEY_RESTART))
			continue;
		a = lookup_value(old_config, schema[i].path, G_VARIANT_TYPE_ANY);
		b = lookup_value(new_config, schema[i].path, G_VARIANT_TYPE_ANY);
		if (!g_variant_equal(a, b))
			g_ptr_array_add(out, g_strdup(schema[i].path));
	}
	g_ptr_array_add(out, NULL);
	return (GStrv)g_ptr_array_free(out, FALSE);
}

/**
 * lrs_config_generate_defaults:
 *
 * Generates the commented example configuration (data/default-config.yaml)
 * from the schema, followed by commented examples of the free-form
 * sections.
 *
 * Returns: (transfer full): YAML text
 */
gchar *
lrs_config_generate_defaults(void)
{
	GString *out;

	out = g_string_new(
		"# libresearch configuration\n"
		"#\n"
		"# GENERATED by `make generate` from the schema in src/config/lrs-config.c.\n"
		"# Copy it to ~/.config/libresearch/config.yaml (or /etc/libresearch/)\n"
		"# and keep only what you change; every key shown is the default.\n"
		"# Keys marked [restart] need a restart to take effect after SIGHUP.\n\n");
	append_schema_yaml(out, NULL, TRUE, FALSE);
	g_string_append(out,
		"\n# Per-engine overrides, and whole engine definitions (see docs/engines.org).\n"
		"# engines:\n"
		"#   startpage:\n"
		"#     enabled: false\n"
		"#   ddg:\n"
		"#     weight: 1.5\n"
		"#     timeout_ms: 3000\n"
		"#   yacy:\n"
		"#     enabled: true\n"
		"#     instance: http://127.0.0.1:8090\n"
		"#   forgejo:                       # your Forgejo servers; !fj searches them all\n"
		"#     instance: https://git.example.org\n"
		"#     token_env: FORGEJO_TOKEN     # or token / token_file\n"
		"#     token_env_file: ~/.config/libresearch/tokens.env   # optional; export lines are fine\n"
		"#   fj-work:                       # another server: any id plus base: forgejo\n"
		"#     base: forgejo\n"
		"#     name: Work Forgejo\n"
		"#     instance: https://forge.work.example\n"
		"#     token_file: ~/.config/libresearch/fj-work.token\n"
		"#   venture:                       # your VENTURE records; only via !venture\n"
		"#     instance: http://127.0.0.1:8747\n"
		"#     token_env: VENTURE_TOKEN     # a vk_... token; or token / token_file\n"
		"#     token_env_file: ~/.config/libresearch/tokens.env\n"
		"\n# Result lenses: block domains, boost them, or rewrite their host.\n"
		"# lenses:\n"
		"#   block: [pinterest.com, quora.com]\n"
		"#   boost:\n"
		"#     wikipedia.org: 1.5\n"
		"#     archlinux.org: 1.3\n"
		"#   rewrite:\n"
		"#     reddit.com: old.reddit.com\n"
		"\n# Extra bangs (the built-in list is in data/bangs.yaml).\n"
		"# bangs:\n"
		"#   - trigger: aw\n"
		"#     name: ArchWiki\n"
		"#     url: \"https://wiki.archlinux.org/index.php?search={query}\"\n"
		"#   - trigger: rs\n"
		"#     name: Rust code\n"
		"#     category: code\n"
		"#     engines: [github, crates]\n"
		"\n# Modules (GModule .so and crispy .c plugins) and their settings.\n"
		"# modules:\n"
		"#   infobox-hash:\n"
		"#     enabled: true\n"
		"#\n"
		"#   # AI summaries and follow-up chat on results pages (docs/ai.org).\n"
		"#   # Built only with `make AI=1`; opt-in: nothing runs without enabled: true.\n"
		"#   # Uncomment the `modules:` line above too, or these lines nest under plugins:.\n"
		"#   ai:\n"
		"#     enabled: true\n"
		"#     provider: \"\"               # ai-glib provider; empty uses the app scope's (ai-tui)\n"
		"#     model: \"\"                  # empty uses the app scope's model\n"
		"#     app: ai-tui                # which ai-glib application defaults to follow\n"
		"#     ai_config: \"\"              # extra ai-glib config file on top of ~/.config/ai-glib/config.yaml\n"
		"#     allow_files: false         # true lets agent CLIs read/write files and run commands\n"
		"#     allow_public: false        # required to run on a server.public instance\n"
		"#     local_only: false          # refuse providers that leave this network (hosted APIs, CLIs, cloud models)\n"
		"#     auto_summary: false        # summarize on page load instead of on a click\n"
		"#     max_results: 8             # results given to the model (1-30)\n"
		"#     read_pages: 3              # top pages whose text is fetched (0-10)\n"
		"#     page_chars: 4000           # characters kept per page\n"
		"#     max_tokens: 1024           # answer length cap\n"
		"#     timeout: 180               # seconds per answer\n"
		"#     ttl: 3600                  # seconds a conversation lives unused\n"
		"#     max_conversations: 200\n"
		"#     max_turns: 20              # follow-up questions per conversation\n"
		"#     per_minute: 6              # summaries + questions per client per minute\n"
		"#     max_busy: 4                # answers generated at once\n"
		"#     system_prompt: \"\"          # empty uses the built-in instructions\n"
		"#     workdir: \"\"                # agent CLI working directory; empty: a private empty dir\n"
		"#     research: true             # offer deep research: read the relevant pages, cited answer\n"
		"#     research_pages: 6          # pages deep research reads in full (1-20)\n"
		"#     research_chars: 12000      # characters kept per page read\n"
		"#     research_min_relevance: 0.7  # with decide: only pages judged at least this relevant\n"
		"#     research_max_tokens: 3000  # length cap of a deep research answer\n"
		"#\n"
		"#   # Research mode, a private answer engine: search, read the best pages,\n"
		"#   # a model writes an answer citing them [n] (docs/research.org). /research,\n"
		"#   # `libresearch research`, /api/v1/research and the LQL command\n"
		"#   # `research \"question\"`. Built only with `make AI=1`; opt-in.\n"
		"#   research:\n"
		"#     enabled: true\n"
		"#     provider: \"\"               # empty: apps.ai-tui's provider (e.g. ollama for local-only)\n"
		"#     model: \"\"                  # empty: apps.ai-tui's model\n"
		"#     app: ai-tui                # ai-glib app scope whose defaults apply\n"
		"#     ai_config: \"\"              # extra ai-glib config file\n"
		"#     allow_files: false         # let agent CLIs read and write local files\n"
		"#     allow_public: false        # required to run on a server.public instance\n"
		"#     local_only: false          # refuse providers that leave this network (hosted APIs, CLIs, cloud models)\n"
		"#     workdir: \"\"                # agent CLI working directory; empty: a private empty dir\n"
		"#     system_prompt: \"\"          # empty uses the built-in research instructions\n"
		"#     pages: 6                   # pages read per run\n"
		"#     max_pages: 12              # the most a query or request may ask for (up to 20)\n"
		"#     page_chars: 12000          # characters kept per page read\n"
		"#     min_relevance: 0.7         # with decide: only pages judged at least this relevant\n"
		"#     max_per_domain: 2          # sources from one host; 0: no limit\n"
		"#     concurrency: 4             # pages fetched at once\n"
		"#     deep: false                # deep by default (follow-up searches)\n"
		"#     deep_queries: 3            # follow-up searches a deep run makes (1-6)\n"
		"#     max_tokens: 3000           # answer length cap\n"
		"#     timeout: 240               # seconds per model answer\n"
		"#     cache_max_age: 604800      # use a personal index copy this fresh (s); -1: never\n"
		"#     archive_fallback: true     # read a dead page from its newest Wayback Machine copy\n"
		"#     per_minute: 3              # web runs per client per minute\n"
		"#     max_busy: 2                # runs at once, every surface\n"
		"#     ttl: 3600                  # seconds a web run is kept for its page\n"
		"#     max_runs: 50               # web runs kept\n"
		"#     max_turns: 20              # follow-up questions per web run; 0: none\n"
		"#\n"
		"#   # Typed AI decisions on results: hides and demotes results a decision model\n"
		"#   # judges irrelevant (docs/decide.org). Built only with `make AI=1`; opt-in.\n"
		"#   # Two ready examples: a local Ollama decision model (free, private; run\n"
		"#   # `ollama pull tev1` first), or TypeSafe Jev (hosted; results are sent to\n"
		"#   # api.typesafe.ai). For Jev, comment the ollama lines and uncomment the jev ones.\n"
		"#   # Uncomment the `modules:` line above too.\n"
		"#   decide:\n"
		"#     enabled: true\n"
		"#     backend: ollama            # auto, ollama, jev (= typesafe), laya\n"
		"#     # backend: jev\n"
		"#     model: tev1                # Ollama: tev1, tev1:0.8b, any decision model you pulled\n"
		"#     # model: jev-latest        # Jev: jev-latest, jev-preview, jev-1.14.0\n"
		"#     api_key_file: \"\"           # Ollama needs none\n"
		"#     # api_key_file: ~/.config/libresearch/typesafe.key   # Jev; or set TYPESAFE_API_KEY\n"
		"#     base_url: \"\"               # empty: the backend's own (OLLAMA_HOST or localhost:11434; api.typesafe.ai)\n"
		"#     ai_config: \"\"              # extra ai-glib config file (Ollama URL and key)\n"
		"#     timeout_ms: 5000           # a slower answer leaves the results unfiltered\n"
		"#     relevance: true            # judge each result: is it about what the query wants?\n"
		"#     drop_below: 0.15           # hide results judged less likely than this (\"N hidden by Jev\")\n"
		"#     demote: true               # lower the rank of results the model is unsure about\n"
		"#     annotate: false            # show each result's relevance (extra.relevance)\n"
		"#     display_name: \"\"           # who hid results, as shown; empty: the model (\"Jev\")\n"
		"#     categories: [web, news, code]\n"
		"#     max_results: 30            # results judged per search (top by rank)\n"
		"#     cache_ttl: 86400           # seconds an answer is reused; 0 asks every time\n"
		"#     allow_public: false        # required to run on a server.public instance\n"
		"#\n"
		"#   # Personal index: a local full-text index (SQLite FTS5) of the pages\n"
		"#   # libresearch reads, searched as the engine \"index\" (docs/personal-index.org).\n"
		"#   # Built only with `make INDEX=1`; opt-in. It is browsing history on disk:\n"
		"#   # mode 0600, never shared, `libresearch index forget|purge` to remove.\n"
		"#   index:\n"
		"#     enabled: true\n"
		"#     path: \"\"                   # empty: $XDG_DATA_HOME/libresearch/index.db\n"
		"#     auto_save: true            # save every page libresearch reads (fetch, AI summaries, research)\n"
		"#     save_button: false         # a \"save\" button on each result\n"
		"#     max_pages: 10000           # automatically saved pages kept; 0: no limit\n"
		"#     max_age_days: 365          # automatically saved pages kept this long; 0: forever\n"
		"#     max_chars: 50000           # text kept per page\n"
		"#     results: 10                # results per page from the index engine\n"
		"#     exclude: []                # hosts never saved, e.g. [mail.example.org, bank.example]\n"
		"#     allow_public: false        # required to run on a server.public instance\n");
	return g_string_free(out, FALSE);
}

/**
 * lrs_config_generate_reference:
 *
 * Generates the org-mode reference table (docs/config-reference.org).
 *
 * Returns: (transfer full): org text
 */
gchar *
lrs_config_generate_reference(void)
{
	GString *out;
	guint i;

	out = g_string_new(
		"#+title: Configuration reference\n"
		"#+description: Every libresearch configuration key, generated from the schema\n"
		"#+authors: libresearch\n"
		"#+categories: libresearch reference\n\n"
		"# GENERATED by `make generate` from src/config/lrs-config.c; do not edit.\n\n"
		"| Key | Type | Default | Restart | Description |\n"
		"|-----+------+---------+---------+-------------|\n");
	for (i = 0; i < G_N_ELEMENTS(schema); i++) {
		const LrsConfigKey *key = &schema[i];
		const gchar *type;
		g_autofree gchar *type_text = NULL;
		g_autofree gchar *help = NULL;

		switch (key->type) {
		case LRS_CONFIG_TYPE_STRING: type = "string"; break;
		case LRS_CONFIG_TYPE_INT:    type = "int"; break;
		case LRS_CONFIG_TYPE_BOOL:   type = "bool"; break;
		case LRS_CONFIG_TYPE_DOUBLE: type = "double"; break;
		case LRS_CONFIG_TYPE_STRV:   type = "list"; break;
		case LRS_CONFIG_TYPE_CHOICE: type = "choice"; break;
		default:                     type = "?"; break;
		}
		if (key->type == LRS_CONFIG_TYPE_INT)
			type_text = g_strdup_printf("int %" G_GINT64_FORMAT "..%" G_GINT64_FORMAT,
			                            key->min, key->max);
		else if (key->type == LRS_CONFIG_TYPE_CHOICE)
			type_text = g_strdup_printf("one of =%s=", key->choices);
		else
			type_text = g_strdup(type);
		/* "|" would split an org table cell */
		help = g_strdup(key->help);
		g_strdelimit(help, "|", '/');
		g_strdelimit(type_text, "|", '/');
		g_string_append_printf(out, "| =%s= | %s | =%s= | %s | %s%s |\n",
		                       key->path, type_text,
		                       key->default_value[0] != '\0' ? key->default_value : "\"\"",
		                       (key->flags & LRS_CONFIG_KEY_RESTART) ? "yes" : "no",
		                       help,
		                       (key->flags & LRS_CONFIG_KEY_SECRET) ? " (secret)" : "");
	}
	/* free-form sections are documented where they are explained */
	g_string_append(out,
		"\n=engines=, =lenses=, =bangs= and =modules= are free-form sections: see [[file:engines.org][engines.org]], "
		"[[file:bangs-and-lenses.org][bangs-and-lenses.org]] and [[file:plugins.org][plugins.org]]. "
		"The AI modules' keys are listed in [[file:ai.org][ai.org]] (=modules.ai.*=) and [[file:decide.org][decide.org]] (=modules.decide.*=).\n");
	return g_string_free(out, FALSE);
}
