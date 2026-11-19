/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-declarative-engine.c - engines defined entirely in YAML */

#include "lrs-error.h"
#include "engine/lrs-declarative-engine.h"
#include "model/lrs-constraint.h"
#include "core/lrs-json-path.h"
#include "core/lrs-template.h"
#include "core/lrs-text.h"
#include "core/lrs-url.h"
#include "config/lrs-secret.h"

#include <libxml/HTMLparser.h>
#include <libxml/parser.h>
#include <libxml/xpath.h>
#include <libxml/xpathInternals.h>
#include <string.h>

/*
 * A declarative engine is described by a YAML mapping; see
 * docs/engines.org for the full reference. In short:
 *
 *   id: mojeek
 *   name: Mojeek
 *   categories: [web]
 *   format: html                     # html | xml | json
 *   url: "https://www.mojeek.com/search?q={query}&s={offset}"
 *   paging: { start: 1, step: 10 }   # {offset} = start + (page - 1) * step
 *   results: "//ul[@class='results-standard']/li"
 *   fields:
 *     url: ".//a[@class='title']/@href"
 *     title: ".//a[@class='title']"
 *     snippet: ".//p[@class='s']"
 *   block_markers: ["captcha"]
 *
 * Field specs are an XPath (html/xml) or a JSON path (json), a template
 * such as "https://crates.io/crates/{id}" whose placeholders are paths, a
 * list of alternatives (the first non-empty wins), or a mapping
 * {xpath: "@m", json: "purl"} that reads a JSON document out of an
 * attribute.
 */

typedef enum
{
	FORMAT_HTML = 0,
	FORMAT_XML,
	FORMAT_JSON
} Format;

static const gchar * const format_names[] = { "html", "xml", "json" };

typedef struct
{
	gchar  *xpath;
	gchar  *json;
	gchar  *tmpl;
} FieldAlt;

typedef GPtrArray Field; /* FieldAlt*, first non-empty result wins */

enum
{
	FIELD_URL = 0,
	FIELD_TITLE,
	FIELD_SNIPPET,
	FIELD_THUMBNAIL,
	FIELD_IMAGE,
	FIELD_PUBLISHED,
	FIELD_AUTHOR,
	N_FIELDS
};

static const gchar * const field_names[N_FIELDS] = {
	"url", "title", "snippet", "thumbnail", "image", "published", "author"
};

/* Keys a definition may use; anything else is a typo and an error. */
static const gchar * const definition_keys[] = {
	"id", "name", "description", "homepage", "categories", "format", "method",
	"url", "body", "body_type", "headers", "paging", "time_range", "safesearch",
	"vars", "instance", "results", "fields", "unwrap", "block_markers",
	"empty_markers", "expect_markers", "namespaces", "max_results", "user_agent",
	"enabled", "weight", "timeout_ms",
	"token", "token_file", "token_env", "token_env_file", "allow_public", "token_required", "confidential",
	"operators", NULL
};

/* The templates an "operators" block may give (plus "qualifiers"). */
static const gchar * const operator_keys[] = {
	"site", "not_site", "filetype", "not_filetype", "intitle", "not_intitle", "inurl", "not_inurl",
	"intext", "not_intext", "phrase", "not_phrase", "exclude", "after", "before", "or", "or_join",
	"qualifiers", NULL
};

/* Keys an engines.<id> override may use on a built-in engine. */
static const gchar * const override_keys[] = {
	"enabled", "weight", "timeout_ms", "instance", "vars", "max_results", "user_agent",
	"token", "token_file", "token_env", "token_env_file", "allow_public", NULL
};

/* Keys an engines.<id> entry deriving a new engine from another may add. */
static const gchar * const derived_keys[] = {
	"base", "name", "description", "homepage", NULL
};

struct _LrsDeclarativeEngine
{
	LrsEngine     parent_instance;

	Format        format;
	gchar        *method;
	gchar        *url;
	gchar        *body;
	gchar        *body_type;
	GHashTable   *headers;          /* name -> template */
	gint64        paging_start;
	gint64        paging_step;
	GHashTable   *time_range_map;   /* nick -> value */
	GHashTable   *safesearch_map;   /* nick -> value */
	GHashTable   *vars;             /* name -> value */
	gchar        *results;
	Field        *fields[N_FIELDS];
	GHashTable   *extra;            /* name -> Field* */
	GPtrArray    *unwrap_params;    /* gchar* */
	GPtrArray    *unwrap_regexes;   /* GRegex* */
	GStrv         block_markers;
	GStrv         empty_markers;
	GStrv         expect_markers;
	GHashTable   *namespaces;       /* prefix -> uri */
	GHashTable   *operators;        /* constraint template name -> template */
	GHashTable   *qualifiers;       /* extra field -> template */
	guint         max_results;
	gchar        *user_agent;
	YamlMapping  *definition;       /* as written, for engines deriving from this one */
	gchar        *token;            /* {token}: never in vars, never shown */
	gchar        *token_error;      /* why the configured token could not be read */
	gboolean      allow_public;     /* a token may be used on a server.public instance */
	gboolean      default_enabled;  /* the definition's "enabled" */
	gboolean      token_required;   /* off until a token is configured */
};

G_DEFINE_FINAL_TYPE(LrsDeclarativeEngine, lrs_declarative_engine, LRS_TYPE_ENGINE)

static void
field_alt_free(
	gpointer  data
){
	FieldAlt *alt = data;

	g_free(alt->xpath);
	g_free(alt->json);
	g_free(alt->tmpl);
	g_free(alt);
}

static void
field_free(
	gpointer  data
){
	if (data != NULL)
		g_ptr_array_unref((GPtrArray *)data);
}

static void
lrs_declarative_engine_finalize(GObject *object)
{
	LrsDeclarativeEngine *self = LRS_DECLARATIVE_ENGINE(object);
	guint i;

	g_free(self->method);
	g_free(self->url);
	g_free(self->body);
	g_free(self->body_type);
	g_hash_table_unref(self->headers);
	g_hash_table_unref(self->time_range_map);
	g_hash_table_unref(self->safesearch_map);
	g_hash_table_unref(self->vars);
	g_free(self->results);
	for (i = 0; i < N_FIELDS; i++)
		field_free(self->fields[i]);
	g_hash_table_unref(self->extra);
	g_ptr_array_unref(self->unwrap_params);
	g_ptr_array_unref(self->unwrap_regexes);
	g_strfreev(self->block_markers);
	g_strfreev(self->empty_markers);
	g_strfreev(self->expect_markers);
	g_hash_table_unref(self->namespaces);
	g_hash_table_unref(self->operators);
	g_hash_table_unref(self->qualifiers);
	g_free(self->user_agent);
	if (self->definition != NULL)
		yaml_mapping_unref(self->definition);
	if (self->token != NULL)
		memset(self->token, 0, strlen(self->token));
	g_free(self->token);
	g_free(self->token_error);
	G_OBJECT_CLASS(lrs_declarative_engine_parent_class)->finalize(object);
}

static GHashTable *
new_string_table(void)
{
	return g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
}

static void
lrs_declarative_engine_init(LrsDeclarativeEngine *self)
{
	self->method = g_strdup("GET");
	self->headers = new_string_table();
	self->time_range_map = new_string_table();
	self->safesearch_map = new_string_table();
	self->vars = new_string_table();
	self->extra = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, field_free);
	self->unwrap_params = g_ptr_array_new_with_free_func(g_free);
	self->unwrap_regexes = g_ptr_array_new_with_free_func((GDestroyNotify)g_regex_unref);
	self->namespaces = new_string_table();
	self->operators = new_string_table();
	self->qualifiers = new_string_table();
	self->paging_start = 0;
	self->paging_step = 10;
	self->max_results = 20;

	/* namespaces common in RSS/Atom feeds */
	g_hash_table_insert(self->namespaces, g_strdup("media"), g_strdup("http://search.yahoo.com/mrss/"));
	g_hash_table_insert(self->namespaces, g_strdup("dc"), g_strdup("http://purl.org/dc/elements/1.1/"));
	g_hash_table_insert(self->namespaces, g_strdup("atom"), g_strdup("http://www.w3.org/2005/Atom"));
	g_hash_table_insert(self->namespaces, g_strdup("content"), g_strdup("http://purl.org/rss/1.0/modules/content/"));
}

/* ------------------------------------------------------------------------ */
/* Definition parsing                                                       */
/* ------------------------------------------------------------------------ */

static const gchar *
get_scalar(
	YamlMapping   *map,
	const gchar   *name,
	const gchar   *engine_id,
	gboolean       required,
	GError       **error
){
	YamlNode *node = yaml_mapping_get_member(map, name);

	if (node == NULL || yaml_node_get_node_type(node) == YAML_NODE_NULL) {
		if (required)
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "engine '%s': '%s' is required", engine_id, name);
		return NULL;
	}
	if (yaml_node_get_node_type(node) != YAML_NODE_SCALAR) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
		            "engine '%s': '%s' must be a scalar", engine_id, name);
		return NULL;
	}
	return yaml_node_get_scalar(node);
}

/* Fills @table from a mapping of scalars. */
static gboolean
load_string_map(
	YamlMapping   *map,
	const gchar   *name,
	GHashTable    *table,
	const gchar   *engine_id,
	GError       **error
){
	YamlNode *node = yaml_mapping_get_member(map, name);
	YamlMapping *members;
	guint i;

	if (node == NULL || yaml_node_get_node_type(node) == YAML_NODE_NULL)
		return TRUE;
	if (yaml_node_get_node_type(node) != YAML_NODE_MAPPING) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
		            "engine '%s': '%s' must be a mapping", engine_id, name);
		return FALSE;
	}
	members = yaml_node_get_mapping(node);
	for (i = 0; i < yaml_mapping_get_size(members); i++) {
		YamlNode *value = yaml_mapping_get_value(members, i);

		if (yaml_node_get_node_type(value) == YAML_NODE_NULL) {
			g_hash_table_replace(table, g_strdup(yaml_mapping_get_key(members, i)), g_strdup(""));
			continue;
		}
		if (yaml_node_get_node_type(value) != YAML_NODE_SCALAR) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "engine '%s': %s.%s must be a scalar", engine_id, name,
			            yaml_mapping_get_key(members, i));
			return FALSE;
		}
		g_hash_table_replace(table, g_strdup(yaml_mapping_get_key(members, i)),
		                     g_strdup(yaml_node_get_scalar(value)));
	}
	return TRUE;
}

/*
 * operators: the engine's own query syntax for search constraints, as
 * templates over {value} (and {op} for qualifiers):
 *
 *   operators:
 *     site: "site:{value}"
 *     not_site: "-site:{value}"
 *     phrase: "\"{value}\""
 *     after: "after:{value}"          # {value} is YYYY-MM-DD
 *     or: "({items})"                 # alternatives; or_join defaults to " OR "
 *     qualifiers:
 *       stars: "stars:{op}{value}"    # {op} is "" for =, else > >= < <=
 */
static gboolean
parse_operators(
	LrsDeclarativeEngine  *self,
	YamlMapping           *definition,
	const gchar           *id,
	GError               **error
){
	YamlNode *node = yaml_mapping_get_member(definition, "operators");
	YamlMapping *map;
	GHashTableIter iter;
	gpointer key;
	gpointer value;
	guint i;

	if (node == NULL || yaml_node_get_node_type(node) == YAML_NODE_NULL)
		return TRUE;
	if (yaml_node_get_node_type(node) != YAML_NODE_MAPPING) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "engine '%s': 'operators' must be a mapping", id);
		return FALSE;
	}
	map = yaml_node_get_mapping(node);
	for (i = 0; i < yaml_mapping_get_size(map); i++) {
		const gchar *name = yaml_mapping_get_key(map, i);

		if (!g_strv_contains(operator_keys, name)) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "engine '%s': unknown operator '%s'", id, name);
			return FALSE;
		}
		if (g_strcmp0(name, "qualifiers") == 0) {
			if (!load_string_map(map, "qualifiers", self->qualifiers, id, error))
				return FALSE;
			continue;
		}
		if (yaml_node_get_node_type(yaml_mapping_get_value(map, i)) != YAML_NODE_SCALAR) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "engine '%s': operators.%s must be a string", id, name);
			return FALSE;
		}
		g_hash_table_replace(self->operators, g_strdup(name),
		                     g_strdup(yaml_node_get_scalar(yaml_mapping_get_value(map, i))));
	}
	g_hash_table_iter_init(&iter, self->operators);
	while (g_hash_table_iter_next(&iter, &key, &value)) {
		if (!lrs_template_validate(value, error))
			return FALSE;
	}
	g_hash_table_iter_init(&iter, self->qualifiers);
	while (g_hash_table_iter_next(&iter, &key, &value)) {
		if (!lrs_template_validate(value, error))
			return FALSE;
	}
	return TRUE;
}

static gboolean
load_strv(
	YamlMapping   *map,
	const gchar   *name,
	GStrv         *out,
	const gchar   *engine_id,
	GError       **error
){
	YamlNode *node = yaml_mapping_get_member(map, name);
	YamlSequence *seq;
	GPtrArray *items;
	guint i;

	if (node == NULL || yaml_node_get_node_type(node) == YAML_NODE_NULL)
		return TRUE;
	if (yaml_node_get_node_type(node) == YAML_NODE_SCALAR) {
		g_strfreev(*out);
		*out = g_new0(gchar *, 2);
		(*out)[0] = g_strdup(yaml_node_get_scalar(node));
		return TRUE;
	}
	if (yaml_node_get_node_type(node) != YAML_NODE_SEQUENCE) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
		            "engine '%s': '%s' must be a list", engine_id, name);
		return FALSE;
	}
	seq = yaml_node_get_sequence(node);
	items = g_ptr_array_new();
	for (i = 0; i < yaml_sequence_get_length(seq); i++) {
		YamlNode *item = yaml_sequence_get_element(seq, i);

		if (yaml_node_get_node_type(item) != YAML_NODE_SCALAR) {
			g_ptr_array_set_free_func(items, g_free);
			g_ptr_array_unref(items);
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "engine '%s': %s[%u] must be a string", engine_id, name, i);
			return FALSE;
		}
		g_ptr_array_add(items, g_strdup(yaml_node_get_scalar(item)));
	}
	g_ptr_array_add(items, NULL);
	g_strfreev(*out);
	*out = (GStrv)g_ptr_array_free(items, FALSE);
	return TRUE;
}

/* Parses one alternative: a scalar or an {xpath, json, template} mapping. */
static FieldAlt *
parse_field_alt(
	LrsDeclarativeEngine  *self,
	YamlNode              *node,
	const gchar           *where,
	GError               **error
){
	g_autoptr(GError) local = NULL;
	FieldAlt *alt;
	const gchar *id = lrs_engine_get_id(LRS_ENGINE(self));

	alt = g_new0(FieldAlt, 1);
	if (yaml_node_get_node_type(node) == YAML_NODE_SCALAR) {
		const gchar *text = yaml_node_get_scalar(node);

		if (lrs_template_has_placeholders(text))
			alt->tmpl = g_strdup(text);
		else if (self->format == FORMAT_JSON)
			alt->json = g_strdup(text);
		else
			alt->xpath = g_strdup(text);
	} else if (yaml_node_get_node_type(node) == YAML_NODE_MAPPING) {
		YamlMapping *map = yaml_node_get_mapping(node);
		guint i;

		for (i = 0; i < yaml_mapping_get_size(map); i++) {
			const gchar *key = yaml_mapping_get_key(map, i);
			YamlNode *value = yaml_mapping_get_value(map, i);

			if (yaml_node_get_node_type(value) != YAML_NODE_SCALAR ||
			    (g_strcmp0(key, "xpath") != 0 && g_strcmp0(key, "json") != 0 &&
			     g_strcmp0(key, "template") != 0)) {
				field_alt_free(alt);
				g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
				            "engine '%s': %s: field mappings take scalar xpath, json and template keys",
				            id, where);
				return NULL;
			}
		}
		alt->xpath = g_strdup(yaml_mapping_get_string_member(map, "xpath"));
		alt->json = g_strdup(yaml_mapping_get_string_member(map, "json"));
		alt->tmpl = g_strdup(yaml_mapping_get_string_member(map, "template"));
		if (alt->xpath == NULL && alt->json == NULL && alt->tmpl == NULL) {
			field_alt_free(alt);
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "engine '%s': %s: empty field mapping", id, where);
			return NULL;
		}
		if (alt->xpath != NULL && self->format == FORMAT_JSON) {
			field_alt_free(alt);
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "engine '%s': %s: xpath is not available for json engines", id, where);
			return NULL;
		}
	} else {
		field_alt_free(alt);
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
		            "engine '%s': %s must be a string, a mapping or a list", id, where);
		return NULL;
	}

	if (alt->tmpl != NULL && !lrs_template_validate(alt->tmpl, &local)) {
		field_alt_free(alt);
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "engine '%s': %s: %s",
		            id, where, local->message);
		return NULL;
	}
	if (alt->xpath != NULL) {
		xmlXPathCompExprPtr compiled = xmlXPathCompile((const xmlChar *)alt->xpath);

		if (compiled == NULL) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "engine '%s': %s: invalid XPath '%s'", id, where, alt->xpath);
			field_alt_free(alt);
			return NULL;
		}
		xmlXPathFreeCompExpr(compiled);
	}
	return alt;
}

static Field *
parse_field(
	LrsDeclarativeEngine  *self,
	YamlNode              *node,
	const gchar           *where,
	GError               **error
){
	Field *field;
	guint i;

	field = g_ptr_array_new_with_free_func(field_alt_free);
	if (yaml_node_get_node_type(node) == YAML_NODE_SEQUENCE) {
		YamlSequence *seq = yaml_node_get_sequence(node);

		for (i = 0; i < yaml_sequence_get_length(seq); i++) {
			FieldAlt *alt = parse_field_alt(self, yaml_sequence_get_element(seq, i), where, error);

			if (alt == NULL) {
				g_ptr_array_unref(field);
				return NULL;
			}
			g_ptr_array_add(field, alt);
		}
	} else {
		FieldAlt *alt = parse_field_alt(self, node, where, error);

		if (alt == NULL) {
			g_ptr_array_unref(field);
			return NULL;
		}
		g_ptr_array_add(field, alt);
	}
	if (field->len == 0) {
		g_ptr_array_unref(field);
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "engine '%s': %s is empty",
		            lrs_engine_get_id(LRS_ENGINE(self)), where);
		return NULL;
	}
	return field;
}

static gboolean
parse_fields(
	LrsDeclarativeEngine  *self,
	YamlMapping           *definition,
	GError               **error
){
	const gchar *id = lrs_engine_get_id(LRS_ENGINE(self));
	YamlNode *node = yaml_mapping_get_member(definition, "fields");
	YamlMapping *fields;
	guint i;
	guint f;

	if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_MAPPING) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
		            "engine '%s': 'fields' must be a mapping with at least url", id);
		return FALSE;
	}
	fields = yaml_node_get_mapping(node);
	for (i = 0; i < yaml_mapping_get_size(fields); i++) {
		const gchar *name = yaml_mapping_get_key(fields, i);
		YamlNode *value = yaml_mapping_get_value(fields, i);
		g_autofree gchar *where = g_strconcat("fields.", name, NULL);
		gboolean known = FALSE;

		if (g_strcmp0(name, "extra") == 0) {
			YamlMapping *extra;
			guint j;

			if (yaml_node_get_node_type(value) != YAML_NODE_MAPPING) {
				g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
				            "engine '%s': fields.extra must be a mapping", id);
				return FALSE;
			}
			extra = yaml_node_get_mapping(value);
			for (j = 0; j < yaml_mapping_get_size(extra); j++) {
				g_autofree gchar *extra_where = g_strconcat("fields.extra.",
				                                            yaml_mapping_get_key(extra, j), NULL);
				Field *field = parse_field(self, yaml_mapping_get_value(extra, j),
				                           extra_where, error);

				if (field == NULL)
					return FALSE;
				g_hash_table_replace(self->extra, g_strdup(yaml_mapping_get_key(extra, j)), field);
			}
			continue;
		}
		for (f = 0; f < N_FIELDS; f++) {
			if (g_strcmp0(name, field_names[f]) == 0) {
				field_free(self->fields[f]);
				self->fields[f] = parse_field(self, value, where, error);
				if (self->fields[f] == NULL)
					return FALSE;
				known = TRUE;
				break;
			}
		}
		if (!known) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "engine '%s': unknown field '%s' (use fields.extra for engine facts)",
			            id, name);
			return FALSE;
		}
	}
	if (self->fields[FIELD_URL] == NULL) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "engine '%s': fields.url is required", id);
		return FALSE;
	}
	return TRUE;
}

static gboolean
parse_unwrap(
	LrsDeclarativeEngine  *self,
	YamlMapping           *definition,
	GError               **error
){
	const gchar *id = lrs_engine_get_id(LRS_ENGINE(self));
	YamlNode *node = yaml_mapping_get_member(definition, "unwrap");
	YamlSequence *seq;
	guint i;

	if (node == NULL || yaml_node_get_node_type(node) == YAML_NODE_NULL)
		return TRUE;
	if (yaml_node_get_node_type(node) != YAML_NODE_SEQUENCE) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "engine '%s': 'unwrap' must be a list", id);
		return FALSE;
	}
	seq = yaml_node_get_sequence(node);
	for (i = 0; i < yaml_sequence_get_length(seq); i++) {
		YamlMapping *rule = yaml_sequence_get_mapping_element(seq, i);
		const gchar *param;
		const gchar *pattern;

		if (rule == NULL) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "engine '%s': unwrap[%u] must be {param: name} or {regex: pattern}", id, i);
			return FALSE;
		}
		param = yaml_mapping_get_string_member(rule, "param");
		pattern = yaml_mapping_get_string_member(rule, "regex");
		if (param != NULL) {
			g_ptr_array_add(self->unwrap_params, g_strdup(param));
		} else if (pattern != NULL) {
			g_autoptr(GError) local = NULL;
			GRegex *regex = g_regex_new(pattern, G_REGEX_OPTIMIZE, 0, &local);

			if (regex == NULL) {
				g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "engine '%s': unwrap[%u]: %s",
				            id, i, local->message);
				return FALSE;
			}
			g_ptr_array_add(self->unwrap_regexes, regex);
		} else {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "engine '%s': unwrap[%u] must be {param: name} or {regex: pattern}", id, i);
			return FALSE;
		}
	}
	return TRUE;
}

static gboolean
parse_paging(
	LrsDeclarativeEngine  *self,
	YamlMapping           *definition,
	GError               **error
){
	const gchar *id = lrs_engine_get_id(LRS_ENGINE(self));
	YamlNode *node = yaml_mapping_get_member(definition, "paging");
	YamlMapping *map;
	const gchar *text;

	if (node == NULL || yaml_node_get_node_type(node) == YAML_NODE_NULL)
		return TRUE;
	if (yaml_node_get_node_type(node) == YAML_NODE_SCALAR) {
		text = yaml_node_get_scalar(node);
		if (g_ascii_strcasecmp(text, "false") == 0 || g_ascii_strcasecmp(text, "no") == 0) {
			g_object_set(self, "paging", FALSE, NULL);
			return TRUE;
		}
		if (g_ascii_strcasecmp(text, "true") == 0 || g_ascii_strcasecmp(text, "yes") == 0)
			return TRUE;
	}
	if (yaml_node_get_node_type(node) != YAML_NODE_MAPPING) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
		            "engine '%s': 'paging' must be false or {start: N, step: N}", id);
		return FALSE;
	}
	map = yaml_node_get_mapping(node);
	if ((text = yaml_mapping_get_string_member(map, "start")) != NULL &&
	    !g_ascii_string_to_signed(text, 10, -1000000, 1000000, &self->paging_start, NULL)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "engine '%s': paging.start must be an integer", id);
		return FALSE;
	}
	if ((text = yaml_mapping_get_string_member(map, "step")) != NULL &&
	    !g_ascii_string_to_signed(text, 10, 0, 1000000, &self->paging_step, NULL)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "engine '%s': paging.step must be an integer", id);
		return FALSE;
	}
	return TRUE;
}

static gboolean
check_keys(
	YamlMapping          *map,
	const gchar * const  *allowed,
	const gchar          *engine_id,
	const gchar          *what,
	GError              **error
){
	guint i;

	for (i = 0; i < yaml_mapping_get_size(map); i++) {
		if (!g_strv_contains(allowed, yaml_mapping_get_key(map, i))) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "engine '%s': unknown %s key '%s'",
			            engine_id, what, yaml_mapping_get_key(map, i));
			return FALSE;
		}
	}
	return TRUE;
}

/**
 * lrs_engine_definition_is_complete: (skip)
 * @mapping: an engines.<id> mapping
 *
 * Returns: %TRUE if @mapping defines a whole engine (it has a url) rather
 *   than overriding an existing one
 */
gboolean
lrs_engine_definition_is_complete(
	YamlMapping  *mapping
){
	return mapping != NULL && yaml_mapping_has_member(mapping, "url");
}

/*
 * Disables an engine whose URL needs a variable that has no value, or
 * whose configured token could not be read (searching without it would
 * quietly return only public results).
 */
static void
check_required_vars(
	LrsDeclarativeEngine  *self
){
	GHashTableIter iter;
	gpointer key;
	gpointer value;

	g_hash_table_iter_init(&iter, self->vars);
	while (g_hash_table_iter_next(&iter, &key, &value)) {
		g_autofree gchar *needle = g_strconcat("{", (const gchar *)key, NULL);

		if (((const gchar *)value)[0] == '\0' && strstr(self->url, needle) != NULL) {
			g_autofree gchar *reason = g_strdup_printf(
				"needs engines.%s.%s to be configured",
				lrs_engine_get_id(LRS_ENGINE(self)), g_strcmp0(key, "instance") == 0 ?
				"instance" : (const gchar *)key);

			lrs_engine_set_disabled_reason(LRS_ENGINE(self), reason);
			return;
		}
	}
	if (self->token_error != NULL) {
		lrs_engine_set_disabled_reason(LRS_ENGINE(self), self->token_error);
		return;
	}
	if (self->token_required && self->token == NULL) {
		g_autofree gchar *reason = g_strdup_printf(
			"needs a token: engines.%s.token, token_file or token_env",
			lrs_engine_get_id(LRS_ENGINE(self)));

		lrs_engine_set_disabled_reason(LRS_ENGINE(self), reason);
		return;
	}
	/* configured now: back to what the definition says (an override's
	 * own "enabled" is applied after this by the caller) */
	if (lrs_engine_get_disabled_reason(LRS_ENGINE(self)) != NULL) {
		lrs_engine_set_disabled_reason(LRS_ENGINE(self), NULL);
		lrs_engine_set_enabled(LRS_ENGINE(self), self->default_enabled);
	}
}

/*
 * token / token_file / token_env (+ token_env_file) and allow_public from
 * a definition or an override. A token that cannot be read is not an
 * error here: it disables the engine with the reason (see
 * lrs_declarative_engine_get_token_error(), which the context reports as
 * a warning). Only a malformed allow_public fails.
 */
static gboolean
load_token(
	LrsDeclarativeEngine  *self,
	YamlMapping           *map,
	GError               **error
){
	g_autofree gchar *where = g_strdup_printf("engines.%s", lrs_engine_get_id(LRS_ENGINE(self)));
	g_autofree gchar *token = NULL;
	g_autoptr(GError) local = NULL;
	const gchar *text;

	if ((text = yaml_mapping_get_string_member(map, "allow_public")) != NULL) {
		if (g_ascii_strcasecmp(text, "true") == 0 || g_ascii_strcasecmp(text, "yes") == 0)
			self->allow_public = TRUE;
		else if (g_ascii_strcasecmp(text, "false") == 0 || g_ascii_strcasecmp(text, "no") == 0)
			self->allow_public = FALSE;
		else {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "%s.allow_public must be true or false", where);
			return FALSE;
		}
	}
	if (!lrs_secret_is_configured(map, "token"))
		return TRUE;
	g_clear_pointer(&self->token_error, g_free);
	if (!lrs_secret_resolve(map, "token", where, &token, &local)) {
		self->token_error = g_strdup(local->message);
		return TRUE;
	}
	if (self->token != NULL)
		memset(self->token, 0, strlen(self->token));
	g_free(self->token);
	self->token = g_steal_pointer(&token);
	/* what a token can see is the owner's, not the public's */
	lrs_engine_set_confidential(LRS_ENGINE(self), TRUE);
	return TRUE;
}

/**
 * lrs_declarative_engine_new: (skip)
 * @definition: the engine mapping
 * @source: (nullable): where it came from, for diagnostics
 * @error: return location for a #GError
 *
 * Builds and validates an engine. Unknown keys, malformed XPath or
 * templates and missing required keys are errors.
 *
 * Returns: (transfer full) (nullable): the engine
 */
LrsEngine *
lrs_declarative_engine_new(
	YamlMapping  *definition,
	const gchar  *source,
	GError      **error
){
	g_autoptr(LrsDeclarativeEngine) self = NULL;
	g_autoptr(GError) local = NULL;
	const gchar *id;
	const gchar *text;
	guint categories;
	guint i;

	g_return_val_if_fail(definition != NULL, NULL);

	id = yaml_mapping_get_string_member(definition, "id");
	if (id == NULL || id[0] == '\0') {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "%s: engine definition without an id",
		            source != NULL ? source : "engine");
		return NULL;
	}
	for (text = id; *text != '\0'; text++) {
		if (!g_ascii_isalnum(*text) && *text != '-' && *text != '_') {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "engine id '%s' may only contain letters, digits, '-' and '_'", id);
			return NULL;
		}
	}
	if (!check_keys(definition, definition_keys, id, "definition", error))
		return NULL;

	categories = lrs_category_mask_from_node(yaml_mapping_get_member(definition, "categories"), &local);
	if (categories == 0) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "engine '%s': %s", id,
		            local != NULL ? local->message : "'categories' is required");
		return NULL;
	}

	self = g_object_new(LRS_TYPE_DECLARATIVE_ENGINE, "id", id, "categories", categories, NULL);
	lrs_engine_set_source(LRS_ENGINE(self), source);
	g_object_set(self,
	             "name", yaml_mapping_get_string_member(definition, "name"),
	             "description", yaml_mapping_get_string_member(definition, "description"),
	             "homepage", yaml_mapping_get_string_member(definition, "homepage"),
	             NULL);

	text = get_scalar(definition, "format", id, FALSE, error);
	if (text == NULL && error != NULL && *error != NULL)
		return NULL;
	if (text != NULL) {
		gboolean found = FALSE;

		for (i = 0; i < G_N_ELEMENTS(format_names); i++) {
			if (g_ascii_strcasecmp(text, format_names[i]) == 0) {
				self->format = (Format)i;
				found = TRUE;
			}
		}
		if (!found) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "engine '%s': format must be html, xml or json", id);
			return NULL;
		}
	}

	text = get_scalar(definition, "url", id, TRUE, error);
	if (text == NULL)
		return NULL;
	if (!lrs_template_validate(text, error))
		return NULL;
	if (strstr(text, "{token") != NULL) {
		/* URLs end up in logs and error messages; send it in a header */
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
		            "engine '%s': {token} may not appear in the url (use a header)", id);
		return NULL;
	}
	self->url = g_strdup(text);

	if ((text = yaml_mapping_get_string_member(definition, "method")) != NULL) {
		if (g_ascii_strcasecmp(text, "GET") != 0 && g_ascii_strcasecmp(text, "POST") != 0) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "engine '%s': method must be GET or POST", id);
			return NULL;
		}
		g_free(self->method);
		self->method = g_ascii_strup(text, -1);
	}
	if ((text = yaml_mapping_get_string_member(definition, "body")) != NULL) {
		if (!lrs_template_validate(text, error))
			return NULL;
		self->body = g_strdup(text);
	}
	self->body_type = g_strdup(yaml_mapping_get_string_member(definition, "body_type"));
	if (self->body_type == NULL)
		self->body_type = g_strdup("application/x-www-form-urlencoded");

	if (!load_string_map(definition, "headers", self->headers, id, error) ||
	    !load_string_map(definition, "time_range", self->time_range_map, id, error) ||
	    !load_string_map(definition, "safesearch", self->safesearch_map, id, error) ||
	    !load_string_map(definition, "vars", self->vars, id, error) ||
	    !load_string_map(definition, "namespaces", self->namespaces, id, error) ||
	    !parse_operators(self, definition, id, error))
		return NULL;
	if ((text = yaml_mapping_get_string_member(definition, "instance")) != NULL)
		g_hash_table_replace(self->vars, g_strdup("instance"), g_strdup(text));
	if (yaml_mapping_has_member(definition, "instance") &&
	    !g_hash_table_contains(self->vars, "instance"))
		g_hash_table_replace(self->vars, g_strdup("instance"), g_strdup(""));

	if (!parse_paging(self, definition, error))
		return NULL;

	self->results = g_strdup(yaml_mapping_get_string_member(definition, "results"));
	if (self->results == NULL && self->format != FORMAT_JSON) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
		            "engine '%s': 'results' (an XPath selecting one node per result) is required", id);
		return NULL;
	}
	if (self->results != NULL && self->format != FORMAT_JSON) {
		xmlXPathCompExprPtr compiled = xmlXPathCompile((const xmlChar *)self->results);

		if (compiled == NULL) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "engine '%s': invalid results XPath '%s'", id, self->results);
			return NULL;
		}
		xmlXPathFreeCompExpr(compiled);
	}

	if (!parse_fields(self, definition, error) || !parse_unwrap(self, definition, error))
		return NULL;
	if (!load_strv(definition, "block_markers", &self->block_markers, id, error) ||
	    !load_strv(definition, "empty_markers", &self->empty_markers, id, error) ||
	    !load_strv(definition, "expect_markers", &self->expect_markers, id, error))
		return NULL;
	self->user_agent = g_strdup(yaml_mapping_get_string_member(definition, "user_agent"));

	if ((text = yaml_mapping_get_string_member(definition, "max_results")) != NULL) {
		guint64 n;

		if (!g_ascii_string_to_unsigned(text, 10, 1, 100, &n, NULL)) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "engine '%s': max_results must be between 1 and 100", id);
			return NULL;
		}
		self->max_results = (guint)n;
	}

	/* enabled/weight/timeout_ms share the override code path */
	if (!lrs_engine_configure(LRS_ENGINE(self), definition, error))
		return NULL;
	self->default_enabled = lrs_engine_get_enabled(LRS_ENGINE(self));
	if ((text = yaml_mapping_get_string_member(definition, "token_required")) != NULL) {
		if (g_ascii_strcasecmp(text, "true") == 0 || g_ascii_strcasecmp(text, "yes") == 0)
			self->token_required = TRUE;
		else if (g_ascii_strcasecmp(text, "false") != 0 && g_ascii_strcasecmp(text, "no") != 0) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "engine '%s': token_required must be true or false", id);
			return NULL;
		}
	}
	if ((text = yaml_mapping_get_string_member(definition, "confidential")) != NULL) {
		if (g_ascii_strcasecmp(text, "true") == 0 || g_ascii_strcasecmp(text, "yes") == 0)
			lrs_engine_set_confidential(LRS_ENGINE(self), TRUE);
		else if (g_ascii_strcasecmp(text, "false") != 0 && g_ascii_strcasecmp(text, "no") != 0) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "engine '%s': confidential must be true or false", id);
			return NULL;
		}
	}
	if (!load_token(self, definition, error))
		return NULL;
	self->definition = yaml_mapping_ref(definition);
	check_required_vars(self);
	return LRS_ENGINE(g_steal_pointer(&self));
}

/**
 * lrs_declarative_engine_new_from_data:
 * @yaml: YAML text holding one engine mapping
 * @length: length, or -1 if NUL-terminated
 * @source: (nullable): name for diagnostics
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the engine
 */
LrsEngine *
lrs_declarative_engine_new_from_data(
	const gchar  *yaml,
	gssize        length,
	const gchar  *source,
	GError      **error
){
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) local = NULL;
	YamlNode *root;

	if (!yaml_parser_load_from_data(parser, yaml, length, &local)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "%s: %s",
		            source != NULL ? source : "engine", local->message);
		return NULL;
	}
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "%s: an engine definition must be a mapping",
		            source != NULL ? source : "engine");
		return NULL;
	}
	return lrs_declarative_engine_new(yaml_node_get_mapping(root), source, error);
}

/**
 * lrs_declarative_engine_new_derived: (skip)
 * @base: the engine to copy
 * @id: the new engine's id
 * @config: its engines.<id> mapping: "base" plus optional name,
 *   description and homepage, and any override key (instance, token...)
 * @error: return location for a #GError
 *
 * Makes another instance of @base under a new id, for example a second
 * Forgejo server. The new engine is in @base's family, so naming the
 * family (a bang's engine list, --engines) selects every instance.
 *
 * Returns: (transfer full) (nullable): the engine
 */
LrsEngine *
lrs_declarative_engine_new_derived(
	LrsDeclarativeEngine  *base,
	const gchar           *id,
	YamlMapping           *config,
	GError               **error
){
	g_autoptr(YamlNode) wrapped = NULL;
	g_autoptr(YamlNode) copy = NULL;
	g_autoptr(YamlMapping) overrides = NULL;
	g_autoptr(LrsEngine) engine = NULL;
	YamlMapping *definition;
	guint i;

	g_return_val_if_fail(LRS_IS_DECLARATIVE_ENGINE(base), NULL);
	g_return_val_if_fail(id != NULL, NULL);
	g_return_val_if_fail(config != NULL, NULL);

	/* split the entry: descriptive keys edit the copied definition, the
	 * rest go through the override path like engines.<builtin> */
	wrapped = yaml_node_new_mapping(base->definition);
	copy = yaml_node_copy(wrapped);
	definition = yaml_node_get_mapping(copy);
	yaml_mapping_set_string_member(definition, "id", id);
	overrides = yaml_mapping_new();
	for (i = 0; i < yaml_mapping_get_size(config); i++) {
		const gchar *key = yaml_mapping_get_key(config, i);
		g_autoptr(YamlNode) value = yaml_node_copy(yaml_mapping_get_value(config, i));

		/* set_member takes its own reference */
		if (g_strcmp0(key, "base") == 0)
			continue;
		if (g_strv_contains(derived_keys, key)) {
			yaml_mapping_set_member(definition, key, value);
		} else if (g_strv_contains(override_keys, key)) {
			yaml_mapping_set_member(overrides, key, value);
		} else {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "engines.%s: unknown key '%s' for an engine based on '%s'",
			            id, key, lrs_engine_get_id(LRS_ENGINE(base)));
			return NULL;
		}
	}
	/* the base's own token is not inherited by another server */
	yaml_mapping_remove_member(definition, "token");
	yaml_mapping_remove_member(definition, "token_file");
	yaml_mapping_remove_member(definition, "token_env");
	yaml_mapping_remove_member(definition, "token_env_file");

	engine = lrs_declarative_engine_new(definition, "config", error);
	if (engine == NULL)
		return NULL;
	lrs_engine_set_family(engine, lrs_engine_get_family(LRS_ENGINE(base)));
	if (!lrs_engine_configure(engine, overrides, error))
		return NULL;
	return g_steal_pointer(&engine);
}

/**
 * lrs_declarative_engine_has_token:
 * @self: a #LrsDeclarativeEngine
 *
 * Returns: %TRUE if a token is configured for the {token} placeholder
 */
gboolean
lrs_declarative_engine_has_token(
	LrsDeclarativeEngine  *self
){
	g_return_val_if_fail(LRS_IS_DECLARATIVE_ENGINE(self), FALSE);
	return self->token != NULL;
}

/**
 * lrs_declarative_engine_get_token_error:
 * @self: a #LrsDeclarativeEngine
 *
 * Returns: (transfer none) (nullable): why the configured token could not
 *   be read (the engine is disabled meanwhile), or %NULL
 */
const gchar *
lrs_declarative_engine_get_token_error(
	LrsDeclarativeEngine  *self
){
	g_return_val_if_fail(LRS_IS_DECLARATIVE_ENGINE(self), NULL);
	return self->token_error;
}

/**
 * lrs_declarative_engine_get_allow_public:
 * @self: a #LrsDeclarativeEngine
 *
 * Returns: %TRUE if the engine may use its token on a server.public
 *   instance (engines.<id>.allow_public)
 */
gboolean
lrs_declarative_engine_get_allow_public(
	LrsDeclarativeEngine  *self
){
	g_return_val_if_fail(LRS_IS_DECLARATIVE_ENGINE(self), FALSE);
	return self->allow_public;
}

/**
 * lrs_declarative_engine_get_format:
 * @self: a #LrsDeclarativeEngine
 *
 * Returns: (transfer none): "html", "xml" or "json"
 */
const gchar *
lrs_declarative_engine_get_format(
	LrsDeclarativeEngine  *self
){
	g_return_val_if_fail(LRS_IS_DECLARATIVE_ENGINE(self), NULL);
	return format_names[self->format];
}

/**
 * lrs_declarative_engine_get_var:
 * @self: a #LrsDeclarativeEngine
 * @name: a variable name, e.g. "instance"
 *
 * Returns: (transfer none) (nullable): the value
 */
const gchar *
lrs_declarative_engine_get_var(
	LrsDeclarativeEngine  *self,
	const gchar           *name
){
	g_return_val_if_fail(LRS_IS_DECLARATIVE_ENGINE(self), NULL);
	return g_hash_table_lookup(self->vars, name);
}

/* engines.<id> overrides: instance, vars, max_results, user_agent. */
static gboolean
lrs_declarative_engine_configure(
	LrsEngine    *engine,
	YamlMapping  *config,
	GError      **error
){
	LrsDeclarativeEngine *self = LRS_DECLARATIVE_ENGINE(engine);
	const gchar *id = lrs_engine_get_id(engine);
	const gchar *text;

	/* a full definition was validated by the constructor */
	if (!lrs_engine_definition_is_complete(config) &&
	    !check_keys(config, override_keys, id, "override", error))
		return FALSE;
	if (lrs_engine_definition_is_complete(config))
		return TRUE;

	if (!load_string_map(config, "vars", self->vars, id, error))
		return FALSE;
	if ((text = yaml_mapping_get_string_member(config, "instance")) != NULL) {
		gsize len = strlen(text);
		gchar *value = g_strdup(text);

		/* "https://host/" and "https://host" mean the same instance */
		if (len > 1 && value[len - 1] == '/')
			value[len - 1] = '\0';
		g_hash_table_replace(self->vars, g_strdup("instance"), value);
	}
	if ((text = yaml_mapping_get_string_member(config, "max_results")) != NULL) {
		guint64 n;

		if (!g_ascii_string_to_unsigned(text, 10, 1, 100, &n, NULL)) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "engines.%s.max_results must be between 1 and 100", id);
			return FALSE;
		}
		self->max_results = (guint)n;
	}
	if ((text = yaml_mapping_get_string_member(config, "user_agent")) != NULL) {
		g_free(self->user_agent);
		self->user_agent = g_strdup(text);
	}
	if (!load_token(self, config, error))
		return FALSE;
	if (self->url != NULL)
		check_required_vars(self);
	/* "enabled: false" next to the instance that made it usable wins */
	if (lrs_engine_get_disabled_reason(engine) == NULL &&
	    (text = yaml_mapping_get_string_member(config, "enabled")) != NULL)
		lrs_engine_set_enabled(engine, g_ascii_strcasecmp(text, "true") == 0 ||
		                               g_ascii_strcasecmp(text, "yes") == 0);
	return TRUE;
}

/* ------------------------------------------------------------------------ */
/* Search constraints                                                       */
/* ------------------------------------------------------------------------ */

typedef struct
{
	const LrsConstraint  *constraint;
	const gchar          *items;
} OperatorScope;

static gchar *
lookup_operator_var(
	const gchar  *name,
	gpointer      user_data
){
	OperatorScope *scope = user_data;
	const gchar *op;

	if (g_strcmp0(name, "items") == 0)
		return g_strdup(scope->items);
	if (scope->constraint == NULL)
		return NULL;
	if (g_strcmp0(name, "value") == 0)
		return g_strdup(lrs_constraint_get_value(scope->constraint));
	if (g_strcmp0(name, "op") == 0) {
		op = lrs_constraint_get_op(scope->constraint);
		return g_strdup(op == NULL || g_strcmp0(op, "=") == 0 ? "" : op);
	}
	return NULL;
}

/* The template that expresses @c on this engine, or NULL. */
static const gchar *
operator_template(
	LrsDeclarativeEngine  *self,
	const LrsConstraint   *c
){
	LrsConstraintKind kind = lrs_constraint_get_kind(c);
	gboolean negated = lrs_constraint_get_negated(c);
	const gchar *name;
	const gchar *found;

	if (kind == LRS_CONSTRAINT_QUALIFIER)
		return negated ? NULL : g_hash_table_lookup(self->qualifiers, lrs_constraint_get_field(c));
	if ((kind == LRS_CONSTRAINT_AFTER || kind == LRS_CONSTRAINT_BEFORE) && negated)
		return NULL;
	name = kind == LRS_CONSTRAINT_HOST ? "site" : lrs_constraint_kind_to_string(kind);
	if (negated) {
		g_autofree gchar *not_name = g_strconcat("not_", name, NULL);

		found = g_hash_table_lookup(self->operators, not_name);
		/* "-word" serves a negated text or phrase */
		if (found == NULL && (kind == LRS_CONSTRAINT_INTEXT || kind == LRS_CONSTRAINT_PHRASE))
			found = g_hash_table_lookup(self->operators, "exclude");
		return found;
	}
	return g_hash_table_lookup(self->operators, name);
}

static gchar *
render_constraint(
	LrsDeclarativeEngine  *self,
	const LrsConstraint   *c
){
	const gchar *template_ = operator_template(self, c);
	OperatorScope scope;

	if (template_ == NULL)
		return NULL;
	scope.constraint = c;
	scope.items = NULL;
	return lrs_template_render(template_, lookup_operator_var, &scope, NULL);
}

static gboolean
lrs_declarative_engine_applies_constraint(
	LrsEngine            *engine,
	const LrsConstraint  *constraint
){
	LrsDeclarativeEngine *self = LRS_DECLARATIVE_ENGINE(engine);

	/* an exact host is wider as "site:", so it is always checked */
	if (lrs_constraint_get_kind(constraint) == LRS_CONSTRAINT_HOST)
		return FALSE;
	/* an alternative counts only when the engine can say "or" */
	if (lrs_constraint_get_group(constraint) != 0 && !g_hash_table_contains(self->operators, "or"))
		return FALSE;
	return operator_template(self, constraint) != NULL;
}

/* The time-range bucket an engine without after: uses for an AFTER constraint. */
static const gchar *
time_range_for(
	LrsDeclarativeEngine  *self,
	LrsQuery              *query
){
	static const struct { const gchar *nick; gint64 usec; } buckets[] = {
		{ "day", G_GINT64_CONSTANT(86400000000) },
		{ "week", G_GINT64_CONSTANT(604800000000) },
		{ "month", G_GINT64_CONSTANT(2678400000000) },
		{ "year", G_GINT64_CONSTANT(31622400000000) }
	};
	guint i;

	if (query->constraints == NULL || query->time_range != LRS_TIME_RANGE_ANY ||
	    g_hash_table_contains(self->operators, "after"))
		return NULL;
	for (i = 0; i < query->constraints->len; i++) {
		const LrsConstraint *c = g_ptr_array_index(query->constraints, i);
		gint64 window;
		guint b;

		if (lrs_constraint_get_kind(c) != LRS_CONSTRAINT_AFTER || lrs_constraint_get_negated(c) ||
		    lrs_constraint_get_group(c) != 0)
			continue;
		window = g_get_real_time() - lrs_constraint_get_time(c);
		for (b = 0; b < G_N_ELEMENTS(buckets); b++) {
			const gchar *mapped = g_hash_table_lookup(self->time_range_map, buckets[b].nick);

			if (window <= buckets[b].usec && mapped != NULL && mapped[0] != '\0')
				return mapped;
		}
	}
	return NULL;
}

/**
 * lrs_declarative_engine_render_query:
 * @self: a #LrsDeclarativeEngine
 * @query: a query
 *
 * The query text this engine sends: the text, then each constraint (and
 * each group of alternatives) the engine can express, in its own syntax.
 * Constraints it cannot express are left out; the search service checks
 * them on the results.
 *
 * Returns: (transfer full): the text ({query_raw})
 */
gchar *
lrs_declarative_engine_render_query(
	LrsDeclarativeEngine  *self,
	LrsQuery              *query
){
	GString *out;
	g_autoptr(GArray) groups = NULL;
	guint i;

	g_return_val_if_fail(LRS_IS_DECLARATIVE_ENGINE(self), NULL);
	g_return_val_if_fail(query != NULL, NULL);
	out = g_string_new(query->text);
	if (query->constraints == NULL)
		return g_string_free(out, FALSE);

	groups = g_array_new(FALSE, FALSE, sizeof(guint));
	for (i = 0; i < query->constraints->len; i++) {
		const LrsConstraint *c = g_ptr_array_index(query->constraints, i);
		guint group = lrs_constraint_get_group(c);
		g_autofree gchar *text = NULL;

		if (group != 0) {
			guint g;
			gboolean seen = FALSE;

			for (g = 0; g < groups->len; g++)
				seen = seen || g_array_index(groups, guint, g) == group;
			if (!seen)
				g_array_append_val(groups, group);
			continue;
		}
		text = render_constraint(self, c);
		if (text != NULL && text[0] != '\0')
			g_string_append_printf(out, " %s", text);
	}

	/* each group of alternatives, when every member can be said */
	for (i = 0; i < groups->len && g_hash_table_contains(self->operators, "or"); i++) {
		guint group = g_array_index(groups, guint, i);
		const gchar *join = g_hash_table_lookup(self->operators, "or_join");
		g_autoptr(GString) items = g_string_new(NULL);
		gboolean complete = TRUE;
		guint j;

		for (j = 0; j < query->constraints->len && complete; j++) {
			const LrsConstraint *c = g_ptr_array_index(query->constraints, j);
			g_autofree gchar *text = NULL;

			if (lrs_constraint_get_group(c) != group)
				continue;
			text = render_constraint(self, c);
			if (text == NULL) {
				complete = FALSE;
				break;
			}
			if (items->len > 0)
				g_string_append(items, join != NULL ? join : " OR ");
			g_string_append(items, text);
		}
		if (complete && items->len > 0) {
			OperatorScope scope;
			g_autofree gchar *rendered = NULL;

			scope.constraint = NULL;
			scope.items = items->str;
			rendered = lrs_template_render(g_hash_table_lookup(self->operators, "or"), lookup_operator_var,
			                               &scope, NULL);
			g_string_append_printf(out, " %s", rendered);
		}
	}
	return g_string_free(out, FALSE);
}

/**
 * lrs_declarative_engine_approximates_time:
 * @self: a #LrsDeclarativeEngine
 * @query: a query
 *
 * Returns: %TRUE if the engine has no after: operator but narrows the
 *   query's AFTER constraint with its time-range parameter (a window at
 *   least as wide), so its dateless results may be kept
 */
gboolean
lrs_declarative_engine_approximates_time(
	LrsDeclarativeEngine  *self,
	LrsQuery              *query
){
	g_return_val_if_fail(LRS_IS_DECLARATIVE_ENGINE(self), FALSE);
	return time_range_for(self, query) != NULL;
}

/**
 * lrs_declarative_engine_supports_time_range:
 * @self: a #LrsDeclarativeEngine
 * @time_range: a recency restriction
 *
 * Returns: %TRUE when the engine's "time_range" map has a non-empty value
 *   for @time_range (always %TRUE for %LRS_TIME_RANGE_ANY), so the request
 *   it sends is narrowed by date; %FALSE means its results ignore it
 */
gboolean
lrs_declarative_engine_supports_time_range(
	LrsDeclarativeEngine  *self,
	LrsTimeRange           time_range
){
	const gchar *mapped;

	g_return_val_if_fail(LRS_IS_DECLARATIVE_ENGINE(self), FALSE);
	if (time_range == LRS_TIME_RANGE_ANY)
		return TRUE;
	mapped = g_hash_table_lookup(self->time_range_map, lrs_time_range_to_string(time_range));
	return mapped != NULL && mapped[0] != '\0';
}

/**
 * lrs_declarative_engine_has_operators:
 * @self: a #LrsDeclarativeEngine
 *
 * Returns: %TRUE if the engine defines any operator
 */
gboolean
lrs_declarative_engine_has_operators(
	LrsDeclarativeEngine  *self
){
	g_return_val_if_fail(LRS_IS_DECLARATIVE_ENGINE(self), FALSE);
	return g_hash_table_size(self->operators) > 0 || g_hash_table_size(self->qualifiers) > 0;
}

/* ------------------------------------------------------------------------ */
/* Request building                                                         */
/* ------------------------------------------------------------------------ */

typedef struct
{
	LrsDeclarativeEngine  *self;
	LrsQuery              *query;
} QueryScope;

static gchar *
lookup_query_var(
	const gchar  *name,
	gpointer      user_data
){
	QueryScope *scope = user_data;
	LrsDeclarativeEngine *self = scope->self;
	LrsQuery *query = scope->query;
	const gchar *lang = query->language != NULL ? query->language : "en-US";
	const gchar *value;

	/* the text plus the constraints this engine can express */
	if (g_strcmp0(name, "query") == 0) {
		g_autofree gchar *text = lrs_declarative_engine_render_query(self, query);

		return g_uri_escape_string(text, NULL, FALSE);
	}
	if (g_strcmp0(name, "query_raw") == 0)
		return lrs_declarative_engine_render_query(self, query);
	if (g_strcmp0(name, "page") == 0)
		return g_strdup_printf("%u", query->page);
	if (g_strcmp0(name, "page0") == 0)
		return g_strdup_printf("%u", query->page - 1);
	if (g_strcmp0(name, "offset") == 0)
		return g_strdup_printf("%" G_GINT64_FORMAT,
		                       self->paging_start + (gint64)(query->page - 1) * self->paging_step);
	if (g_strcmp0(name, "limit") == 0)
		return g_strdup_printf("%u", self->max_results);
	if (g_strcmp0(name, "lang") == 0)
		return g_strdup(lang);
	if (g_strcmp0(name, "lang_short") == 0) {
		const gchar *dash = strpbrk(lang, "-_");

		return dash != NULL ? g_ascii_strdown(lang, dash - lang) : g_ascii_strdown(lang, -1);
	}
	if (g_strcmp0(name, "region") == 0) {
		const gchar *dash = strpbrk(lang, "-_");

		return g_ascii_strup(dash != NULL ? dash + 1 : "US", -1);
	}
	if (g_strcmp0(name, "lang_underscore") == 0) {
		gchar *out = g_strdup(lang);

		g_strdelimit(out, "-", '_');
		return out;
	}
	if (g_strcmp0(name, "time_range") == 0) {
		/* an AFTER constraint narrows by time range when there is no after: */
		const gchar *approximate = time_range_for(self, query);

		if (approximate != NULL)
			return g_strdup(approximate);
		value = g_hash_table_lookup(self->time_range_map,
		                            lrs_time_range_to_string(query->time_range));
		return g_strdup(value != NULL ? value : "");
	}
	if (g_strcmp0(name, "safesearch") == 0) {
		value = g_hash_table_lookup(self->safesearch_map,
		                            lrs_safesearch_to_string(query->safesearch));
		return g_strdup(value != NULL ? value : "");
	}
	if (g_strcmp0(name, "version") == 0)
		return g_strdup(LRS_VERSION_STRING);
	if (g_strcmp0(name, "token") == 0)
		return g_strdup(self->token);
	if (g_str_has_prefix(name, "var."))
		name += 4;
	value = g_hash_table_lookup(self->vars, name);
	return g_strdup(value);
}

static SoupMessage *
lrs_declarative_engine_build_message(
	LrsEngine  *engine,
	LrsQuery   *query,
	GError    **error
){
	LrsDeclarativeEngine *self = LRS_DECLARATIVE_ENGINE(engine);
	QueryScope scope;
	g_autofree gchar *url = NULL;
	SoupMessage *message;
	SoupMessageHeaders *headers;
	GHashTableIter iter;
	gpointer key;
	gpointer value;

	scope.self = self;
	scope.query = query;
	url = lrs_template_render(self->url, lookup_query_var, &scope, NULL);
	if (!lrs_url_is_http(url)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
		            "engine '%s' produced an invalid URL '%s'", lrs_engine_get_id(engine), url);
		return NULL;
	}
	message = soup_message_new(self->method, url);
	if (message == NULL) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
		            "engine '%s' produced an unparseable URL '%s'", lrs_engine_get_id(engine), url);
		return NULL;
	}
	headers = soup_message_get_request_headers(message);
	g_hash_table_iter_init(&iter, self->headers);
	while (g_hash_table_iter_next(&iter, &key, &value)) {
		gboolean complete = TRUE;
		g_autofree gchar *rendered = lrs_template_render(value, lookup_query_var, &scope, &complete);

		/* a header whose placeholder has no value (no {token}) is left out */
		if (complete)
			soup_message_headers_replace(headers, key, rendered);
	}
	if (self->user_agent != NULL) {
		g_autofree gchar *ua = lrs_template_render(self->user_agent, lookup_query_var, &scope, NULL);

		soup_message_headers_replace(headers, "User-Agent", ua);
	}
	if (self->body != NULL) {
		gchar *text = lrs_template_render(self->body, lookup_query_var, &scope, NULL);
		g_autoptr(GBytes) data = g_bytes_new_take(text, strlen(text));

		soup_message_set_request_body_from_bytes(message, self->body_type, data);
	}
	return message;
}

/* ------------------------------------------------------------------------ */
/* Parsing                                                                  */
/* ------------------------------------------------------------------------ */

typedef struct
{
	LrsDeclarativeEngine  *self;
	QueryScope            *query;     /* for "{$name}" query variables */
	xmlXPathContextPtr     xpath;     /* html/xml */
	xmlNodePtr             node;      /* current result node */
	JsonNode              *item;      /* json: current result */
	const gchar           *base_uri;
} ItemScope;

/* Text of an XPath result relative to the current node. */
static gchar *
xpath_text(
	ItemScope    *scope,
	const gchar  *expression
){
	xmlXPathObjectPtr result;
	gchar *text = NULL;

	result = xmlXPathNodeEval(scope->node, (const xmlChar *)expression, scope->xpath);
	if (result == NULL)
		return NULL;
	switch (result->type) {
	case XPATH_NODESET:
		if (result->nodesetval != NULL && result->nodesetval->nodeNr > 0) {
			xmlChar *content = xmlNodeGetContent(result->nodesetval->nodeTab[0]);

			if (content != NULL) {
				text = g_strdup((const gchar *)content);
				xmlFree(content);
			}
		}
		break;
	case XPATH_STRING:
		text = g_strdup((const gchar *)result->stringval);
		break;
	case XPATH_NUMBER:
		if (!xmlXPathIsNaN(result->floatval))
			text = g_strdup_printf("%g", result->floatval);
		break;
	default:
		break;
	}
	xmlXPathFreeObject(result);
	return text;
}

static gchar *
lookup_item_var(
	const gchar  *name,
	gpointer      user_data
){
	ItemScope *scope = user_data;

	/* "{$lang_short}" and friends reach the query's variables; never the
	 * token, which would end up in a result */
	if (g_strcmp0(name, "$token") == 0)
		return NULL;
	if (name[0] == '$')
		return scope->query != NULL ? lookup_query_var(name + 1, scope->query) : NULL;
	if (scope->item != NULL)
		return lrs_json_path_get_text(scope->item, name);
	return xpath_text(scope, name);
}

/* Evaluates one field alternative. */
static gchar *
eval_alt(
	ItemScope       *scope,
	const FieldAlt  *alt
){
	if (alt->tmpl != NULL) {
		gboolean complete;
		gchar *out = lrs_template_render(alt->tmpl, lookup_item_var, scope, &complete);

		/* a template with a missing part is not a usable value */
		if (!complete) {
			g_free(out);
			return NULL;
		}
		return out;
	}
	if (alt->xpath != NULL) {
		g_autofree gchar *text = xpath_text(scope, alt->xpath);
		g_autoptr(JsonParser) parser = NULL;

		if (alt->json == NULL || text == NULL)
			return g_steal_pointer(&text);
		/* JSON embedded in an attribute (e.g. Bing images' m="{...}") */
		parser = json_parser_new();
		if (!json_parser_load_from_data(parser, text, -1, NULL))
			return NULL;
		return lrs_json_path_get_text(json_parser_get_root(parser), alt->json);
	}
	if (alt->json != NULL && scope->item != NULL)
		return lrs_json_path_get_text(scope->item, alt->json);
	return NULL;
}

static gchar *
eval_field(
	ItemScope    *scope,
	const Field  *field
){
	guint i;

	if (field == NULL)
		return NULL;
	for (i = 0; i < field->len; i++) {
		gchar *value = eval_alt(scope, g_ptr_array_index(field, i));

		if (value != NULL) {
			g_strstrip(value);
			if (value[0] != '\0')
				return value;
		}
		g_free(value);
	}
	return NULL;
}

/* Text fields: HTML gives text already; XML/JSON often carry markup. */
static gchar *
clean_text(
	LrsDeclarativeEngine  *self,
	gchar                 *raw
){
	gchar *out;

	if (raw == NULL)
		return NULL;
	out = self->format == FORMAT_HTML ? lrs_text_normalize_space(raw) : lrs_text_strip_html(raw);
	g_free(raw);
	if (out[0] == '\0') {
		g_free(out);
		return NULL;
	}
	return out;
}

/* URL fields: resolve, unwrap redirect wrappers, require http(s). */
static gchar *
clean_url(
	LrsDeclarativeEngine  *self,
	const gchar           *base_uri,
	gchar                 *raw
){
	g_autofree gchar *resolved = NULL;
	gchar *current;
	guint i;

	if (raw == NULL)
		return NULL;
	resolved = lrs_url_resolve(base_uri, raw);
	g_free(raw);
	if (resolved == NULL)
		return NULL;
	current = g_steal_pointer(&resolved);

	for (i = 0; i < self->unwrap_params->len; i++) {
		gchar *target = lrs_url_get_query_param(current, g_ptr_array_index(self->unwrap_params, i));

		if (target != NULL && lrs_url_is_http(target)) {
			g_free(current);
			current = target;
			break;
		}
		g_free(target);
	}
	for (i = 0; i < self->unwrap_regexes->len; i++) {
		g_autoptr(GMatchInfo) match = NULL;

		if (g_regex_match(g_ptr_array_index(self->unwrap_regexes, i), current, 0, &match)) {
			g_autofree gchar *group = g_match_info_fetch(match, 1);
			gchar *target = group != NULL ? g_uri_unescape_string(group, NULL) : NULL;

			if (target != NULL && lrs_url_is_http(target)) {
				g_free(current);
				current = target;
				break;
			}
			g_free(target);
		}
	}
	{
		gchar *unwrapped = lrs_url_unwrap_known(current);

		g_free(current);
		current = unwrapped;
	}
	if (!lrs_url_is_http(current)) {
		g_free(current);
		return NULL;
	}
	return current;
}

/* Builds one result from the current scope; NULL if it has no usable URL. */
static LrsResult *
build_result(
	ItemScope  *scope
){
	LrsDeclarativeEngine *self = scope->self;
	g_autofree gchar *url = NULL;
	g_autofree gchar *title = NULL;
	g_autofree gchar *snippet = NULL;
	LrsResult *result;
	GHashTableIter iter;
	gpointer key;
	gpointer value;

	url = clean_url(self, scope->base_uri, eval_field(scope, self->fields[FIELD_URL]));
	if (url == NULL)
		return NULL;
	title = clean_text(self, eval_field(scope, self->fields[FIELD_TITLE]));
	if (title == NULL)
		title = lrs_url_display(url);
	snippet = clean_text(self, eval_field(scope, self->fields[FIELD_SNIPPET]));
	if (snippet != NULL) {
		gchar *short_snippet = lrs_text_truncate(snippet, 600);

		g_free(snippet);
		snippet = short_snippet;
	}

	result = lrs_result_new(url, title, snippet);
	result->thumbnail = clean_url(self, scope->base_uri, eval_field(scope, self->fields[FIELD_THUMBNAIL]));
	result->image = clean_url(self, scope->base_uri, eval_field(scope, self->fields[FIELD_IMAGE]));
	result->published = clean_text(self, eval_field(scope, self->fields[FIELD_PUBLISHED]));
	result->author = clean_text(self, eval_field(scope, self->fields[FIELD_AUTHOR]));

	g_hash_table_iter_init(&iter, self->extra);
	while (g_hash_table_iter_next(&iter, &key, &value)) {
		g_autofree gchar *text = clean_text(self, eval_field(scope, value));

		if (text != NULL)
			lrs_result_set_extra(result, key, text);
	}
	return result;
}

/* Appends @result unless this engine already returned the same page. */
static void
add_unique(
	GPtrArray   *results,
	GHashTable  *seen,
	LrsResult   *result
){
	g_autofree gchar *key = lrs_url_normalize(result->url);

	if (g_hash_table_contains(seen, key)) {
		lrs_result_unref(result);
		return;
	}
	result->normalized_url = g_strdup(key);
	g_hash_table_add(seen, g_steal_pointer(&key));
	g_ptr_array_add(results, result);
}

static GPtrArray *
parse_json(
	LrsDeclarativeEngine  *self,
	QueryScope            *query,
	const gchar           *base_uri,
	GBytes                *body,
	GError               **error
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GPtrArray) items = NULL;
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_autoptr(GError) local = NULL;
	GPtrArray *results;
	gsize length;
	const gchar *data;
	ItemScope scope;
	guint i;

	data = g_bytes_get_data(body, &length);
	if (length == 0 || !json_parser_load_from_data(parser, data, (gssize)length, &local)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_PARSE, "invalid JSON: %s",
		            local != NULL ? local->message : "empty body");
		return NULL;
	}
	items = lrs_json_path_select(json_parser_get_root(parser), self->results);
	/* a path naming an array selects its elements */
	if (items->len == 1 && JSON_NODE_HOLDS_ARRAY((JsonNode *)g_ptr_array_index(items, 0))) {
		JsonArray *array = json_node_get_array(g_ptr_array_index(items, 0));

		g_ptr_array_set_size(items, 0);
		for (i = 0; i < json_array_get_length(array); i++)
			g_ptr_array_add(items, json_array_get_element(array, i));
	}

	memset(&scope, 0, sizeof scope);
	scope.self = self;
	scope.query = query;
	scope.base_uri = base_uri;
	results = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_result_unref);
	for (i = 0; i < items->len && results->len < self->max_results; i++) {
		LrsResult *result;

		scope.item = g_ptr_array_index(items, i);
		if (!JSON_NODE_HOLDS_OBJECT(scope.item))
			continue;
		result = build_result(&scope);
		if (result != NULL)
			add_unique(results, seen, result);
	}
	return results;
}

static void
register_namespace(
	gpointer  key,
	gpointer  value,
	gpointer  user_data
){
	xmlXPathRegisterNs((xmlXPathContextPtr)user_data, (const xmlChar *)key, (const xmlChar *)value);
}

static GPtrArray *
parse_markup(
	LrsDeclarativeEngine  *self,
	QueryScope            *query,
	const gchar           *base_uri,
	GBytes                *body,
	GError               **error
){
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	xmlDocPtr doc;
	xmlXPathContextPtr xpath;
	xmlXPathObjectPtr nodes;
	GPtrArray *results;
	ItemScope scope;
	gsize length;
	const gchar *data;
	gint i;

	data = g_bytes_get_data(body, &length);
	if (length == 0) {
		g_set_error_literal(error, LRS_ERROR, LRS_ERROR_PARSE, "empty body");
		return NULL;
	}
	if (self->format == FORMAT_HTML)
		doc = htmlReadMemory(data, (int)length, base_uri, NULL,
		                     HTML_PARSE_RECOVER | HTML_PARSE_NOERROR | HTML_PARSE_NOWARNING |
		                     HTML_PARSE_NONET);
	else
		/* no XML_PARSE_NOENT and NONET: external entities are never loaded */
		doc = xmlReadMemory(data, (int)length, base_uri, NULL,
		                    XML_PARSE_RECOVER | XML_PARSE_NOERROR | XML_PARSE_NOWARNING |
		                    XML_PARSE_NONET | XML_PARSE_NOCDATA);
	if (doc == NULL) {
		g_set_error_literal(error, LRS_ERROR, LRS_ERROR_PARSE, "unparseable document");
		return NULL;
	}
	xpath = xmlXPathNewContext(doc);
	g_hash_table_foreach(self->namespaces, register_namespace, xpath);
	nodes = xmlXPathEvalExpression((const xmlChar *)self->results, xpath);

	results = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_result_unref);
	memset(&scope, 0, sizeof scope);
	scope.self = self;
	scope.query = query;
	scope.xpath = xpath;
	scope.base_uri = base_uri;
	if (nodes != NULL && nodes->type == XPATH_NODESET && nodes->nodesetval != NULL) {
		for (i = 0; i < nodes->nodesetval->nodeNr && results->len < self->max_results; i++) {
			LrsResult *result;

			scope.node = nodes->nodesetval->nodeTab[i];
			result = build_result(&scope);
			if (result != NULL)
				add_unique(results, seen, result);
		}
	}
	if (nodes != NULL)
		xmlXPathFreeObject(nodes);
	xmlXPathFreeContext(xpath);
	xmlFreeDoc(doc);
	return results;
}

static GPtrArray *
lrs_declarative_engine_parse(
	LrsEngine    *engine,
	LrsQuery     *query,
	const gchar  *base_uri,
	GBytes       *body,
	GError      **error
){
	LrsDeclarativeEngine *self = LRS_DECLARATIVE_ENGINE(engine);
	QueryScope scope;

	scope.self = self;
	scope.query = query;
	if (self->format == FORMAT_JSON)
		return parse_json(self, &scope, base_uri, body, error);
	return parse_markup(self, &scope, base_uri, body, error);
}

/*
 * Case-insensitive search for any marker in the first 1 MiB of @body. An
 * empty body (an error page with no content, e.g. Yahoo's bare HTTP 500)
 * holds no marker: g_bytes_get_data() returns NULL for it, which
 * g_ascii_strdown() rejects and strstr() would then dereference.
 */
static gboolean
body_contains_any(
	GBytes               *body,
	const gchar * const  *markers
){
	g_autofree gchar *lower = NULL;
	gsize length;
	const gchar *data;
	guint i;

	if (body == NULL || markers == NULL || markers[0] == NULL)
		return FALSE;
	data = g_bytes_get_data(body, &length);
	if (data == NULL || length == 0)
		return FALSE;
	lower = g_ascii_strdown(data, (gssize)MIN(length, 1024 * 1024));
	for (i = 0; markers[i] != NULL; i++) {
		g_autofree gchar *needle = g_ascii_strdown(markers[i], -1);

		if (needle[0] != '\0' && strstr(lower, needle) != NULL)
			return TRUE;
	}
	return FALSE;
}

/*
 * A page with zero results is the ambiguous case. Block markers (captcha
 * text) mean we were refused; empty markers ("no results found") mean an
 * honest empty answer; expect markers are strings a normal results page
 * always contains, so finding them with zero parsed results means the
 * page layout changed under the selectors.
 */
static LrsEngineState
lrs_declarative_engine_classify(
	LrsEngine  *engine,
	guint       http_status,
	GBytes     *body,
	guint       n_results
){
	LrsDeclarativeEngine *self = LRS_DECLARATIVE_ENGINE(engine);
	LrsEngineState base;

	base = LRS_ENGINE_CLASS(lrs_declarative_engine_parent_class)->classify(engine, http_status,
	                                                                       body, n_results);
	if (base == LRS_ENGINE_STATE_FETCH_ERROR &&
	    body_contains_any(body, (const gchar * const *)self->block_markers))
		return LRS_ENGINE_STATE_BLOCKED;
	if (base != LRS_ENGINE_STATE_EMPTY)
		return base;
	if (body_contains_any(body, (const gchar * const *)self->block_markers))
		return LRS_ENGINE_STATE_BLOCKED;
	if (body_contains_any(body, (const gchar * const *)self->empty_markers))
		return LRS_ENGINE_STATE_EMPTY;
	if (body_contains_any(body, (const gchar * const *)self->expect_markers))
		return LRS_ENGINE_STATE_PARSE_MISMATCH;
	return LRS_ENGINE_STATE_EMPTY;
}

static void
lrs_declarative_engine_class_init(LrsDeclarativeEngineClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	LrsEngineClass *engine_class = LRS_ENGINE_CLASS(klass);

	object_class->finalize = lrs_declarative_engine_finalize;
	engine_class->build_message = lrs_declarative_engine_build_message;
	engine_class->parse = lrs_declarative_engine_parse;
	engine_class->classify = lrs_declarative_engine_classify;
	engine_class->configure = lrs_declarative_engine_configure;
	engine_class->applies_constraint = lrs_declarative_engine_applies_constraint;
}
