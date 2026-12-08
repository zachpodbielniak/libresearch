/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-reader-recipe.c - schema.org recipes, and any other page */

#include "lrs-error.h"
#include "reader/lrs-reader-private.h"
#include "config/lrs-config.h"
#include "core/lrs-url.h"
#include "core/lrs-text.h"

#include <libxml/xpath.h>
#include <string.h>

/*
 * Two adapters that read the page itself rather than an API:
 *
 * recipe   the sites in reader.recipe_hosts (and "recipe=" entries in
 *          reader.sites). Nearly every recipe site publishes its recipe as
 *          schema.org Recipe data (<script type="application/ld+json">,
 *          sometimes inside an @graph) for search engines; that data is
 *          the recipe without the life story, the ads or the pop-ups:
 *          ingredients, steps (grouped by HowToSection), yield, times,
 *          nutrition, rating.
 *
 * generic  any other page, only when asked for one page (the /read view,
 *          `libresearch read`, LQL `read "url"`): schema.org Recipe data
 *          when the page has it, otherwise an "article" from schema.org
 *          Article data and Open Graph tags plus the page's readable
 *          blocks (article, then main, then the body, without page
 *          furniture).
 *
 * A recipe site page without recipe data is read as an article as well.
 */

static const gchar * const article_skip[] = {
	"share", "sharing", "social", "related", "comments", "comment", "advertisement", "ad", "ads",
	"newsletter", "subscribe", "promo", "sidebar", "breadcrumb", "breadcrumbs", "cookie", "popup",
	"modal", "author-bio", "jump-to-recipe", "print", "skip-link", "visually-hidden", "sr-only", NULL
};

static const gchar * const article_types[] = {
	"Article", "NewsArticle", "BlogPosting", "TechArticle", "Report", "ScholarlyArticle", "WebPage", NULL
};

static gboolean
recipe_match(
	LrsConfig  *config,
	GUri       *uri
){
	const gchar *host = g_uri_get_host(uri);

	return lrs_reader_config_host_in(config, "reader.recipe_hosts", host) ||
	       lrs_reader_site_match(config, "recipe", host, NULL);
}

static gboolean
generic_match(
	LrsConfig  *config,
	GUri       *uri
){
	(void)config;
	(void)uri;
	return TRUE;
}

static JsonNode *
member(
	JsonObject   *o,
	const gchar  *name
){
	return o != NULL && json_object_has_member(o, name) ? json_object_get_member(o, name) : NULL;
}

/* The first URL of a schema.org image: a string, an ImageObject or a list. */
static gchar *
image_url(
	JsonNode     *node,
	const gchar  *base
){
	if (node == NULL)
		return NULL;
	if (JSON_NODE_HOLDS_ARRAY(node))
		return json_array_get_length(json_node_get_array(node)) > 0
			? image_url(json_array_get_element(json_node_get_array(node), 0), base) : NULL;
	if (JSON_NODE_HOLDS_OBJECT(node))
		return image_url(member(json_node_get_object(node), "url"), base);
	if (JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING)
		return lrs_url_resolve(base, json_node_get_string(node));
	return NULL;
}

/* A <meta property|name=@key content=...> value. */
static gchar *
meta(
	xmlDocPtr     doc,
	const gchar  *key
){
	xmlXPathContextPtr context = xmlXPathNewContext(doc);
	g_autofree gchar *xpath = g_strdup_printf("//meta[@property='%s' or @name='%s']/@content", key, key);
	xmlXPathObjectPtr result = xmlXPathEvalExpression((const xmlChar *)xpath, context);
	gchar *text = NULL;

	if (result != NULL && result->nodesetval != NULL && result->nodesetval->nodeNr > 0) {
		xmlChar *content = xmlNodeGetContent(result->nodesetval->nodeTab[0]);

		if (content != NULL) {
			text = lrs_reader_clean_text((const gchar *)content);
			xmlFree(content);
		}
	}
	if (result != NULL)
		xmlXPathFreeObject(result);
	xmlXPathFreeContext(context);
	return text;
}

static xmlNodePtr
first_node(
	xmlDocPtr     doc,
	const gchar  *xpath
){
	xmlXPathContextPtr context = xmlXPathNewContext(doc);
	xmlXPathObjectPtr result = xmlXPathEvalExpression((const xmlChar *)xpath, context);
	xmlNodePtr node = NULL;

	if (result != NULL && result->nodesetval != NULL && result->nodesetval->nodeNr > 0)
		node = result->nodesetval->nodeTab[0];
	if (result != NULL)
		xmlXPathFreeObject(result);
	xmlXPathFreeContext(context);
	return node;
}

/* ------------------------------------------------------------------------ */
/* Recipes                                                                  */
/* ------------------------------------------------------------------------ */

/* Steps from recipeInstructions: text, HowToStep, HowToSection, lists. */
static void
add_steps(
	JsonNode     *node,
	const gchar  *section,
	JsonArray    *steps,
	guint         depth
){
	guint i;

	if (node == NULL || depth > 4)
		return;
	if (JSON_NODE_HOLDS_ARRAY(node)) {
		JsonArray *array = json_node_get_array(node);

		for (i = 0; i < json_array_get_length(array); i++)
			add_steps(json_array_get_element(array, i), section, steps, depth + 1);
		return;
	}
	if (JSON_NODE_HOLDS_OBJECT(node)) {
		JsonObject *o = json_node_get_object(node);

		if (json_object_has_member(o, "itemListElement")) {
			g_autofree gchar *name = lrs_reader_json_ld_text(member(o, "name"));

			add_steps(member(o, "itemListElement"), name != NULL ? name : section, steps, depth + 1);
			return;
		}
		node = member(o, "text") != NULL ? member(o, "text") : member(o, "name");
	}
	if (node != NULL && JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING) {
		g_autofree gchar *stripped = lrs_text_strip_html(json_node_get_string(node));
		g_auto(GStrv) lines = g_strsplit(stripped, "\n", -1);

		for (i = 0; lines[i] != NULL; i++) {
			g_autofree gchar *text = lrs_reader_clean_text(lines[i]);
			JsonObject *step;

			if (text == NULL)
				continue;
			step = json_object_new();
			lrs_reader_set_string(step, "section", section);
			json_object_set_string_member(step, "text", text);
			json_array_add_object_element(steps, step);
		}
	}
}

/* A schema.org Recipe object as a "recipe" record. */
static JsonObject *
recipe_page(
	LrsReaderJob  *job,
	JsonNode      *node,
	xmlDocPtr      doc,
	const gchar   *url
){
	JsonObject *o = json_node_get_object(node);
	JsonObject *page;
	JsonObject *recipe = json_object_new();
	JsonObject *times = json_object_new();
	JsonObject *nutrition = json_object_new();
	JsonObject *facts;
	JsonArray *ingredients = json_array_new();
	JsonArray *steps = json_array_new();
	g_autoptr(JsonArray) blocks = json_array_new();
	g_autoptr(GPtrArray) items = g_ptr_array_new_with_free_func(g_free);
	g_autofree gchar *site = meta(doc, "og:site_name");
	g_autofree gchar *title = lrs_reader_json_ld_text(member(o, "name"));
	g_autofree gchar *yield = lrs_reader_json_ld_text(member(o, "recipeYield"));
	JsonNode *rating = member(o, "aggregateRating");
	JsonNode *raw_nutrition = member(o, "nutrition");
	JsonNode *raw_ingredients = member(o, "recipeIngredient");
	const gchar *time_keys[][2] = { { "prep", "prepTime" }, { "cook", "cookTime" }, { "total", "totalTime" } };
	const gchar *current_section = NULL;
	guint i;

	page = lrs_reader_page_new("recipe", "recipe", site != NULL ? site : g_uri_get_host(job->uri), url);
	lrs_reader_set_string(page, "title", title);
	lrs_reader_take_string(page, "summary", lrs_reader_json_ld_text(member(o, "description")));
	lrs_reader_take_string(page, "author", lrs_reader_json_ld_text(member(o, "author")));
	lrs_reader_take_string(page, "published", lrs_reader_json_ld_text(member(o, "datePublished")));
	lrs_reader_take_string(page, "updated", lrs_reader_json_ld_text(member(o, "dateModified")));
	lrs_reader_take_string(page, "image", image_url(member(o, "image"), url));
	facts = json_object_get_object_member(page, "facts");

	/* ingredients: a list of strings (older pages: "ingredients") */
	if (raw_ingredients == NULL)
		raw_ingredients = member(o, "ingredients");
	if (raw_ingredients != NULL && JSON_NODE_HOLDS_ARRAY(raw_ingredients)) {
		JsonArray *array = json_node_get_array(raw_ingredients);

		for (i = 0; i < json_array_get_length(array); i++) {
			gchar *text = lrs_reader_json_ld_text(json_array_get_element(array, i));

			if (text == NULL)
				continue;
			json_array_add_string_element(ingredients, text);
			g_ptr_array_add(items, text);
		}
	}
	add_steps(member(o, "recipeInstructions"), NULL, steps, 0);

	/* yield, times, nutrition, rating */
	lrs_reader_set_string(recipe, "yield", yield);
	if (yield != NULL)
		json_object_set_string_member(facts, "yield", yield);
	for (i = 0; i < G_N_ELEMENTS(time_keys); i++) {
		g_autofree gchar *raw = lrs_reader_json_ld_text(member(o, time_keys[i][1]));
		g_autofree gchar *text = lrs_reader_iso_duration_text(raw);

		lrs_reader_set_string(times, time_keys[i][0], text);
		if (text != NULL) {
			g_autofree gchar *key = g_strconcat(time_keys[i][0], "_time", NULL);

			json_object_set_string_member(facts, key, text);
		}
	}
	if (raw_nutrition != NULL && JSON_NODE_HOLDS_OBJECT(raw_nutrition)) {
		JsonObjectIter iter;
		const gchar *name;
		JsonNode *value;

		json_object_iter_init(&iter, json_node_get_object(raw_nutrition));
		while (json_object_iter_next(&iter, &name, &value)) {
			g_autofree gchar *text = NULL;

			if (name[0] == '@')
				continue;
			text = lrs_reader_json_ld_text(value);
			if (text != NULL)
				json_object_set_string_member(nutrition, name, text);
		}
		if (json_object_has_member(nutrition, "calories"))
			json_object_set_string_member(facts, "calories", json_object_get_string_member(nutrition, "calories"));
	}
	lrs_reader_take_string(recipe, "category", lrs_reader_json_ld_text(member(o, "recipeCategory")));
	lrs_reader_take_string(recipe, "cuisine", lrs_reader_json_ld_text(member(o, "recipeCuisine")));
	lrs_reader_take_string(recipe, "keywords", lrs_reader_json_ld_text(member(o, "keywords")));
	if (lrs_reader_json_string(recipe, "cuisine") != NULL)
		json_object_set_string_member(facts, "cuisine", lrs_reader_json_string(recipe, "cuisine"));
	if (rating != NULL && JSON_NODE_HOLDS_OBJECT(rating)) {
		g_autofree gchar *value = lrs_reader_json_ld_text(member(json_node_get_object(rating), "ratingValue"));
		g_autofree gchar *count = lrs_reader_json_ld_text(member(json_node_get_object(rating), "ratingCount"));

		if (count == NULL)
			count = lrs_reader_json_ld_text(member(json_node_get_object(rating), "reviewCount"));
		lrs_reader_set_string(recipe, "rating", value);
		lrs_reader_set_string(recipe, "rating_count", count);
		if (value != NULL) {
			g_autofree gchar *text = count != NULL ? g_strdup_printf("%s (%s ratings)", value, count)
			                                       : g_strdup(value);

			json_object_set_string_member(facts, "rating", text);
		}
	}
	json_object_set_array_member(recipe, "ingredients", ingredients);
	json_object_set_array_member(recipe, "steps", steps);
	json_object_set_object_member(recipe, "times", times);
	json_object_set_object_member(recipe, "nutrition", nutrition);
	json_object_set_object_member(page, "recipe", recipe);

	/* the body: Ingredients, then Instructions grouped by section */
	lrs_reader_blocks_add_heading(blocks, 2, "Ingredients");
	lrs_reader_blocks_add_list(blocks, FALSE, items);
	lrs_reader_blocks_add_heading(blocks, 2, "Instructions");
	g_ptr_array_set_size(items, 0);
	for (i = 0; i < json_array_get_length(steps); i++) {
		JsonObject *step = json_array_get_object_element(steps, i);
		const gchar *section = lrs_reader_json_string(step, "section");

		if (g_strcmp0(section, current_section) != 0) {
			lrs_reader_blocks_add_list(blocks, TRUE, items);
			g_ptr_array_set_size(items, 0);
			if (section != NULL)
				lrs_reader_blocks_add_heading(blocks, 4, section);
			current_section = section;
		}
		g_ptr_array_add(items, g_strdup(json_object_get_string_member(step, "text")));
	}
	lrs_reader_blocks_add_list(blocks, TRUE, items);
	lrs_reader_page_set_body(page, blocks, (guint)lrs_config_get_int(job->config, "reader.max_blocks"));
	return page;
}

/* ------------------------------------------------------------------------ */
/* Articles                                                                 */
/* ------------------------------------------------------------------------ */

static JsonObject *
article_page(
	LrsReaderJob  *job,
	xmlDocPtr      doc,
	const gchar   *url
){
	g_autoptr(JsonArray) blocks = json_array_new();
	g_autoptr(JsonNode) ld = NULL;
	JsonObject *o = NULL;
	JsonObject *page;
	g_autofree gchar *site = meta(doc, "og:site_name");
	g_autofree gchar *title = NULL;
	g_autofree gchar *image = NULL;
	xmlNodePtr root;
	guint i;

	for (i = 0; article_types[i] != NULL && ld == NULL; i++)
		ld = lrs_reader_find_json_ld(doc, article_types[i]);
	o = ld != NULL ? json_node_get_object(ld) : NULL;
	if (site == NULL && o != NULL)
		site = lrs_reader_json_ld_text(member(o, "publisher"));
	page = lrs_reader_page_new("article", job->adapter->id, site != NULL ? site : g_uri_get_host(job->uri), url);

	/* title: schema.org headline, Open Graph, <title>, the first h1 */
	if (o != NULL)
		title = lrs_reader_json_ld_text(member(o, "headline"));
	if (title == NULL)
		title = meta(doc, "og:title");
	if (title == NULL)
		title = lrs_reader_node_text(first_node(doc, "//title"));
	if (title == NULL)
		title = lrs_reader_node_text(first_node(doc, "//h1"));
	lrs_reader_set_string(page, "title", title);
	if (o != NULL) {
		lrs_reader_take_string(page, "author", lrs_reader_json_ld_text(member(o, "author")));
		lrs_reader_take_string(page, "published", lrs_reader_json_ld_text(member(o, "datePublished")));
		lrs_reader_take_string(page, "updated", lrs_reader_json_ld_text(member(o, "dateModified")));
		lrs_reader_take_string(page, "summary", lrs_reader_json_ld_text(member(o, "description")));
		image = image_url(member(o, "image"), url);
	}
	if (json_object_get_null_member(page, "author"))
		lrs_reader_take_string(page, "author", meta(doc, "author"));
	if (json_object_get_null_member(page, "published"))
		lrs_reader_take_string(page, "published", meta(doc, "article:published_time"));
	if (json_object_get_null_member(page, "summary"))
		lrs_reader_take_string(page, "summary", meta(doc, "og:description"));
	if (json_object_get_null_member(page, "summary"))
		lrs_reader_take_string(page, "summary", meta(doc, "description"));
	if (image == NULL) {
		g_autofree gchar *og = meta(doc, "og:image");

		image = og != NULL ? lrs_url_resolve(url, og) : NULL;
	}
	lrs_reader_set_string(page, "image", image);
	{
		xmlNodePtr html = xmlDocGetRootElement(doc);
		xmlChar *lang = html != NULL ? xmlGetProp(html, (const xmlChar *)"lang") : NULL;

		lrs_reader_set_string(page, "lang", (const gchar *)lang);
		if (lang != NULL)
			xmlFree(lang);
	}

	/* the readable part of the page */
	root = first_node(doc, "//article");
	if (root == NULL)
		root = first_node(doc, "//main");
	if (root == NULL)
		root = first_node(doc, "//*[@role='main']");
	if (root == NULL)
		root = first_node(doc, "//body");
	lrs_reader_blocks_from_node(blocks, root, url, article_skip);
	lrs_reader_page_set_body(page, blocks, (guint)lrs_config_get_int(job->config, "reader.max_blocks"));
	return page;
}

/* ------------------------------------------------------------------------ */
/* Both adapters                                                            */
/* ------------------------------------------------------------------------ */

static void
on_page(
	LrsReaderJob  *job,
	GBytes        *body,
	const gchar   *content_type,
	const gchar   *final_url,
	const GError  *error
){
	const gchar *url = final_url != NULL ? final_url : job->url;
	g_autoptr(JsonNode) recipe = NULL;
	JsonObject *page;
	xmlDocPtr doc;

	if (body == NULL) {
		lrs_reader_job_fail_fetch(job, "the page", error);
		return;
	}
	if (content_type != NULL && !g_str_has_prefix(content_type, "text/html") &&
	    !g_str_has_prefix(content_type, "application/xhtml")) {
		lrs_reader_job_fail(job, LRS_ERROR_INVALID_ARGUMENT, "%s: cannot read %s", job->adapter->id, content_type);
		return;
	}
	doc = lrs_reader_parse_html(body, url, content_type);
	if (doc == NULL) {
		lrs_reader_job_fail(job, LRS_ERROR_PARSE, "%s: unparseable page", job->adapter->id);
		return;
	}
	recipe = lrs_reader_find_json_ld(doc, "Recipe");
	page = recipe != NULL ? recipe_page(job, recipe, doc, job->url) : article_page(job, doc, job->url);
	xmlFreeDoc(doc);
	lrs_reader_job_return(job, page);
}

static void
page_start(
	LrsReaderJob  *job
){
	lrs_reader_job_fetch(job, job->url, "text/html,application/xhtml+xml", on_page);
}

const LrsReaderAdapter lrs_reader_adapter_recipe = {
	"recipe",
	"Recipe sites (reader.recipe_hosts): ingredients, steps, times and nutrition from schema.org Recipe data",
	recipe_match,
	page_start,
};

const LrsReaderAdapter lrs_reader_adapter_generic = {
	"generic",
	"Any other page, on request only: schema.org Recipe or Article data and the page's readable blocks",
	generic_match,
	page_start,
};
