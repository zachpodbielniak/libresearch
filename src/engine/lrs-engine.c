/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-engine.c - the search engine contract */

#include "lrs-error.h"
#include "engine/lrs-engine.h"

#include <string.h>

typedef struct
{
	gchar     *id;
	gchar     *name;
	gchar     *description;
	gchar     *homepage;
	gchar     *source;
	gchar     *family;           /* NULL: the id */
	gboolean   confidential;     /* its results may be private data */
	gchar     *disabled_reason;
	guint      categories;
	gdouble    weight;
	guint      timeout_ms;
	gboolean   enabled;
	gboolean   paging;
} LrsEnginePrivate;

G_DEFINE_ABSTRACT_TYPE_WITH_PRIVATE(LrsEngine, lrs_engine, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_ID,
	PROP_NAME,
	PROP_DESCRIPTION,
	PROP_HOMEPAGE,
	PROP_CATEGORIES,
	PROP_WEIGHT,
	PROP_TIMEOUT_MS,
	PROP_ENABLED,
	PROP_PAGING,
	N_PROPS
};

static GParamSpec *properties[N_PROPS];

static void
lrs_engine_finalize(GObject *object)
{
	LrsEnginePrivate *priv = lrs_engine_get_instance_private(LRS_ENGINE(object));

	g_free(priv->id);
	g_free(priv->name);
	g_free(priv->description);
	g_free(priv->homepage);
	g_free(priv->source);
	g_free(priv->family);
	g_free(priv->disabled_reason);
	G_OBJECT_CLASS(lrs_engine_parent_class)->finalize(object);
}

static void
lrs_engine_get_property(
	GObject     *object,
	guint        prop_id,
	GValue      *value,
	GParamSpec  *pspec
){
	LrsEnginePrivate *priv = lrs_engine_get_instance_private(LRS_ENGINE(object));

	switch (prop_id) {
	case PROP_ID:          g_value_set_string(value, priv->id); break;
	case PROP_NAME:        g_value_set_string(value, priv->name); break;
	case PROP_DESCRIPTION: g_value_set_string(value, priv->description); break;
	case PROP_HOMEPAGE:    g_value_set_string(value, priv->homepage); break;
	case PROP_CATEGORIES:  g_value_set_uint(value, priv->categories); break;
	case PROP_WEIGHT:      g_value_set_double(value, priv->weight); break;
	case PROP_TIMEOUT_MS:  g_value_set_uint(value, priv->timeout_ms); break;
	case PROP_ENABLED:     g_value_set_boolean(value, priv->enabled); break;
	case PROP_PAGING:      g_value_set_boolean(value, priv->paging); break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lrs_engine_set_property(
	GObject       *object,
	guint          prop_id,
	const GValue  *value,
	GParamSpec    *pspec
){
	LrsEnginePrivate *priv = lrs_engine_get_instance_private(LRS_ENGINE(object));

	switch (prop_id) {
	case PROP_ID:
		g_free(priv->id);
		priv->id = g_value_dup_string(value);
		break;
	case PROP_NAME:
		g_free(priv->name);
		priv->name = g_value_dup_string(value);
		break;
	case PROP_DESCRIPTION:
		g_free(priv->description);
		priv->description = g_value_dup_string(value);
		break;
	case PROP_HOMEPAGE:
		g_free(priv->homepage);
		priv->homepage = g_value_dup_string(value);
		break;
	case PROP_CATEGORIES:
		priv->categories = g_value_get_uint(value);
		break;
	case PROP_WEIGHT:
		priv->weight = g_value_get_double(value);
		break;
	case PROP_TIMEOUT_MS:
		priv->timeout_ms = g_value_get_uint(value);
		break;
	case PROP_ENABLED:
		lrs_engine_set_enabled(LRS_ENGINE(object), g_value_get_boolean(value));
		break;
	case PROP_PAGING:
		priv->paging = g_value_get_boolean(value);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

/* Default outcome classification shared by most engines. */
static LrsEngineState
lrs_engine_real_classify(
	LrsEngine  *self,
	guint       http_status,
	GBytes     *body,
	guint       n_results
){
	(void)self;
	(void)body;

	if (http_status == 403 || http_status == 429 || http_status == 503)
		return LRS_ENGINE_STATE_BLOCKED;
	/* lookup-style APIs answer "nothing found" with 404 */
	if (http_status == 404 || http_status == 410)
		return LRS_ENGINE_STATE_EMPTY;
	if (http_status < 200 || http_status >= 300)
		return LRS_ENGINE_STATE_FETCH_ERROR;
	return n_results > 0 ? LRS_ENGINE_STATE_OK : LRS_ENGINE_STATE_EMPTY;
}

static gboolean
lrs_engine_real_configure(
	LrsEngine    *self,
	YamlMapping  *config,
	GError      **error
){
	(void)self;
	(void)config;
	(void)error;
	return TRUE;
}

static void
lrs_engine_class_init(LrsEngineClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->finalize = lrs_engine_finalize;
	object_class->get_property = lrs_engine_get_property;
	object_class->set_property = lrs_engine_set_property;
	klass->classify = lrs_engine_real_classify;
	klass->configure = lrs_engine_real_configure;

	/**
	 * LrsEngine:id:
	 *
	 * Stable identifier used in configuration, URLs and output.
	 */
	properties[PROP_ID] = g_param_spec_string("id", NULL, NULL, NULL,
		G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);
	/**
	 * LrsEngine:name:
	 *
	 * Display name.
	 */
	properties[PROP_NAME] = g_param_spec_string("name", NULL, NULL, NULL,
		G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	/**
	 * LrsEngine:description:
	 *
	 * One-line description.
	 */
	properties[PROP_DESCRIPTION] = g_param_spec_string("description", NULL, NULL, NULL,
		G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	/**
	 * LrsEngine:homepage:
	 *
	 * The engine's public site.
	 */
	properties[PROP_HOMEPAGE] = g_param_spec_string("homepage", NULL, NULL, NULL,
		G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	/**
	 * LrsEngine:categories:
	 *
	 * Bitmask of `1 << LrsCategory` values the engine answers.
	 */
	properties[PROP_CATEGORIES] = g_param_spec_uint("categories", NULL, NULL,
		0, G_MAXUINT, 1u << LRS_CATEGORY_WEB, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	/**
	 * LrsEngine:weight:
	 *
	 * Rank-fusion weight; 1.0 is neutral.
	 */
	properties[PROP_WEIGHT] = g_param_spec_double("weight", NULL, NULL,
		0.0, 100.0, 1.0, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	/**
	 * LrsEngine:timeout-ms:
	 *
	 * Per-request deadline; 0 uses search.timeout_ms.
	 */
	properties[PROP_TIMEOUT_MS] = g_param_spec_uint("timeout-ms", NULL, NULL,
		0, 120000, 0, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	/**
	 * LrsEngine:enabled:
	 *
	 * Whether searches use the engine by default.
	 */
	properties[PROP_ENABLED] = g_param_spec_boolean("enabled", NULL, NULL,
		TRUE, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	/**
	 * LrsEngine:paging:
	 *
	 * Whether the engine can serve pages beyond the first.
	 */
	properties[PROP_PAGING] = g_param_spec_boolean("paging", NULL, NULL,
		TRUE, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	g_object_class_install_properties(object_class, N_PROPS, properties);
}

static void
lrs_engine_init(LrsEngine *self)
{
	LrsEnginePrivate *priv = lrs_engine_get_instance_private(self);

	priv->categories = 1u << LRS_CATEGORY_WEB;
	priv->weight = 1.0;
	priv->enabled = TRUE;
	priv->paging = TRUE;
}

/**
 * lrs_engine_get_id:
 * @self: a #LrsEngine
 *
 * Returns: (transfer none): the engine id
 */
const gchar *
lrs_engine_get_id(
	LrsEngine  *self
){
	LrsEnginePrivate *priv;

	g_return_val_if_fail(LRS_IS_ENGINE(self), NULL);
	priv = lrs_engine_get_instance_private(self);
	return priv->id != NULL ? priv->id : "";
}

/**
 * lrs_engine_get_name:
 * @self: a #LrsEngine
 *
 * Returns: (transfer none): the display name (the id when unset)
 */
const gchar *
lrs_engine_get_name(
	LrsEngine  *self
){
	LrsEnginePrivate *priv;

	g_return_val_if_fail(LRS_IS_ENGINE(self), NULL);
	priv = lrs_engine_get_instance_private(self);
	return priv->name != NULL ? priv->name : lrs_engine_get_id(self);
}

/**
 * lrs_engine_get_description:
 * @self: a #LrsEngine
 *
 * Returns: (transfer none) (nullable): the description
 */
const gchar *
lrs_engine_get_description(
	LrsEngine  *self
){
	LrsEnginePrivate *priv;

	g_return_val_if_fail(LRS_IS_ENGINE(self), NULL);
	priv = lrs_engine_get_instance_private(self);
	return priv->description;
}

/**
 * lrs_engine_get_homepage:
 * @self: a #LrsEngine
 *
 * Returns: (transfer none) (nullable): the homepage URL
 */
const gchar *
lrs_engine_get_homepage(
	LrsEngine  *self
){
	LrsEnginePrivate *priv;

	g_return_val_if_fail(LRS_IS_ENGINE(self), NULL);
	priv = lrs_engine_get_instance_private(self);
	return priv->homepage;
}

/**
 * lrs_engine_get_categories:
 * @self: a #LrsEngine
 *
 * Returns: the category bitmask
 */
guint
lrs_engine_get_categories(
	LrsEngine  *self
){
	LrsEnginePrivate *priv;

	g_return_val_if_fail(LRS_IS_ENGINE(self), 0);
	priv = lrs_engine_get_instance_private(self);
	return priv->categories;
}

/**
 * lrs_engine_supports_category:
 * @self: a #LrsEngine
 * @category: a category
 *
 * Returns: %TRUE if the engine answers @category
 */
gboolean
lrs_engine_supports_category(
	LrsEngine    *self,
	LrsCategory   category
){
	return (lrs_engine_get_categories(self) & (1u << category)) != 0;
}

/**
 * lrs_engine_get_weight:
 * @self: a #LrsEngine
 *
 * Returns: the rank-fusion weight
 */
gdouble
lrs_engine_get_weight(
	LrsEngine  *self
){
	LrsEnginePrivate *priv;

	g_return_val_if_fail(LRS_IS_ENGINE(self), 1.0);
	priv = lrs_engine_get_instance_private(self);
	return priv->weight;
}

/**
 * lrs_engine_get_timeout_ms:
 * @self: a #LrsEngine
 *
 * Returns: the per-engine deadline, 0 for the global default
 */
guint
lrs_engine_get_timeout_ms(
	LrsEngine  *self
){
	LrsEnginePrivate *priv;

	g_return_val_if_fail(LRS_IS_ENGINE(self), 0);
	priv = lrs_engine_get_instance_private(self);
	return priv->timeout_ms;
}

/**
 * lrs_engine_get_enabled:
 * @self: a #LrsEngine
 *
 * Returns: %TRUE if enabled by default
 */
gboolean
lrs_engine_get_enabled(
	LrsEngine  *self
){
	LrsEnginePrivate *priv;

	g_return_val_if_fail(LRS_IS_ENGINE(self), FALSE);
	priv = lrs_engine_get_instance_private(self);
	return priv->enabled;
}

/**
 * lrs_engine_set_enabled:
 * @self: a #LrsEngine
 * @enabled: whether searches use the engine by default
 *
 * Enabling clears any disabled reason.
 */
void
lrs_engine_set_enabled(
	LrsEngine  *self,
	gboolean    enabled
){
	LrsEnginePrivate *priv;

	g_return_if_fail(LRS_IS_ENGINE(self));
	priv = lrs_engine_get_instance_private(self);
	priv->enabled = enabled != FALSE;
	if (priv->enabled)
		g_clear_pointer(&priv->disabled_reason, g_free);
}

/**
 * lrs_engine_get_disabled_reason:
 * @self: a #LrsEngine
 *
 * Returns: (transfer none) (nullable): why the engine is unavailable
 *   (e.g. a required instance URL is not configured)
 */
const gchar *
lrs_engine_get_disabled_reason(
	LrsEngine  *self
){
	LrsEnginePrivate *priv;

	g_return_val_if_fail(LRS_IS_ENGINE(self), NULL);
	priv = lrs_engine_get_instance_private(self);
	return priv->disabled_reason;
}

/**
 * lrs_engine_set_disabled_reason:
 * @self: a #LrsEngine
 * @reason: (nullable): why the engine cannot run; non-%NULL also disables it
 *
 * Marks the engine unavailable with a diagnostic, distinct from a user
 * simply turning it off.
 */
void
lrs_engine_set_disabled_reason(
	LrsEngine    *self,
	const gchar  *reason
){
	LrsEnginePrivate *priv;

	g_return_if_fail(LRS_IS_ENGINE(self));
	priv = lrs_engine_get_instance_private(self);
	g_free(priv->disabled_reason);
	priv->disabled_reason = g_strdup(reason);
	if (reason != NULL)
		priv->enabled = FALSE;
}

/**
 * lrs_engine_get_paging:
 * @self: a #LrsEngine
 *
 * Returns: %TRUE if pages beyond the first are supported
 */
gboolean
lrs_engine_get_paging(
	LrsEngine  *self
){
	LrsEnginePrivate *priv;

	g_return_val_if_fail(LRS_IS_ENGINE(self), FALSE);
	priv = lrs_engine_get_instance_private(self);
	return priv->paging;
}

/**
 * lrs_engine_get_source:
 * @self: a #LrsEngine
 *
 * Returns: (transfer none) (nullable): where the engine came from
 *   ("builtin", a file path, or a module name)
 */
const gchar *
lrs_engine_get_source(
	LrsEngine  *self
){
	LrsEnginePrivate *priv;

	g_return_val_if_fail(LRS_IS_ENGINE(self), NULL);
	priv = lrs_engine_get_instance_private(self);
	return priv->source;
}

/**
 * lrs_engine_set_source:
 * @self: a #LrsEngine
 * @source: (nullable): provenance for diagnostics
 *
 * Records where the engine definition came from.
 */
void
lrs_engine_set_source(
	LrsEngine    *self,
	const gchar  *source
){
	LrsEnginePrivate *priv;

	g_return_if_fail(LRS_IS_ENGINE(self));
	priv = lrs_engine_get_instance_private(self);
	g_free(priv->source);
	priv->source = g_strdup(source);
}

/**
 * lrs_engine_get_confidential:
 * @self: a #LrsEngine
 *
 * A confidential engine searches private data (a token's repositories,
 * business records). A search using one is marked
 * #LrsQuery.confidential, and modules that would send its results to
 * another service skip it.
 *
 * Returns: %TRUE if the engine is confidential
 */
gboolean
lrs_engine_get_confidential(
	LrsEngine  *self
){
	LrsEnginePrivate *priv;

	g_return_val_if_fail(LRS_IS_ENGINE(self), FALSE);
	priv = lrs_engine_get_instance_private(self);
	return priv->confidential;
}

/**
 * lrs_engine_set_confidential:
 * @self: a #LrsEngine
 * @confidential: whether its results may be private data
 *
 * See lrs_engine_get_confidential().
 */
void
lrs_engine_set_confidential(
	LrsEngine  *self,
	gboolean    confidential
){
	LrsEnginePrivate *priv;

	g_return_if_fail(LRS_IS_ENGINE(self));
	priv = lrs_engine_get_instance_private(self);
	priv->confidential = confidential != FALSE;
}

/**
 * lrs_engine_get_family:
 * @self: a #LrsEngine
 *
 * The family groups several instances of one kind of engine (every
 * configured Forgejo server is in the "forgejo" family). Naming a family
 * in an explicit engine list (a bang, --engines, ?engines=) selects all
 * of its members; disabling it disables them all.
 *
 * Returns: (transfer none): the family; the engine's id unless set
 */
const gchar *
lrs_engine_get_family(
	LrsEngine  *self
){
	LrsEnginePrivate *priv;

	g_return_val_if_fail(LRS_IS_ENGINE(self), NULL);
	priv = lrs_engine_get_instance_private(self);
	return priv->family != NULL ? priv->family : priv->id;
}

/**
 * lrs_engine_set_family:
 * @self: a #LrsEngine
 * @family: (nullable): the family id; %NULL makes it the engine's id
 *
 * Puts the engine in a family; see lrs_engine_get_family().
 */
void
lrs_engine_set_family(
	LrsEngine    *self,
	const gchar  *family
){
	LrsEnginePrivate *priv;

	g_return_if_fail(LRS_IS_ENGINE(self));
	priv = lrs_engine_get_instance_private(self);
	g_free(priv->family);
	priv->family = g_strdup(family);
}

/**
 * lrs_engine_build_message:
 * @self: a #LrsEngine
 * @query: the query
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the request to send
 */
SoupMessage *
lrs_engine_build_message(
	LrsEngine  *self,
	LrsQuery   *query,
	GError    **error
){
	LrsEngineClass *klass;

	g_return_val_if_fail(LRS_IS_ENGINE(self), NULL);
	g_return_val_if_fail(query != NULL, NULL);

	klass = LRS_ENGINE_GET_CLASS(self);
	if (klass->build_message == NULL) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_MODULE,
		            "engine '%s' does not implement build_message", lrs_engine_get_id(self));
		return NULL;
	}
	return klass->build_message(self, query, error);
}

/**
 * lrs_engine_parse:
 * @self: a #LrsEngine
 * @query: the query the response answers
 * @base_uri: (nullable): the URI the body was fetched from, for resolving
 *   relative links
 * @body: the response body
 * @error: return location for a #GError
 *
 * Every returned result has an http(s) URL, a title, its category set to
 * the query's and this engine listed in its engines.
 *
 * Returns: (transfer full) (element-type LrsResult) (nullable): results
 */
GPtrArray *
lrs_engine_parse(
	LrsEngine    *self,
	LrsQuery     *query,
	const gchar  *base_uri,
	GBytes       *body,
	GError      **error
){
	LrsEngineClass *klass;
	GPtrArray *results;
	guint i;

	g_return_val_if_fail(LRS_IS_ENGINE(self), NULL);
	g_return_val_if_fail(body != NULL, NULL);

	klass = LRS_ENGINE_GET_CLASS(self);
	if (klass->parse == NULL) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_MODULE,
		            "engine '%s' does not implement parse", lrs_engine_get_id(self));
		return NULL;
	}
	results = klass->parse(self, query, base_uri, body, error);
	if (results == NULL)
		return NULL;

	/* enforce the invariants every consumer relies on */
	for (i = 0; i < results->len; i++) {
		LrsResult *result = g_ptr_array_index(results, i);

		result->category = query->category;
		if (result->position == 0)
			result->position = i + 1;
		lrs_result_add_engine(result, lrs_engine_get_id(self));
	}
	return results;
}

/**
 * lrs_engine_is_local:
 * @self: a #LrsEngine
 *
 * Returns: %TRUE when the engine answers from local data
 *   (#LrsEngineClass.search_local) rather than over HTTP
 */
gboolean
lrs_engine_is_local(
	LrsEngine  *self
){
	g_return_val_if_fail(LRS_IS_ENGINE(self), FALSE);
	return LRS_ENGINE_GET_CLASS(self)->search_local != NULL;
}

/**
 * lrs_engine_applies_constraint:
 * @self: a #LrsEngine
 * @constraint: a constraint of a query
 *
 * Returns: %TRUE if the engine translates @constraint into its own
 *   request (its results are still checked where they can decide)
 */
gboolean
lrs_engine_applies_constraint(
	LrsEngine            *self,
	const LrsConstraint  *constraint
){
	LrsEngineClass *klass;

	g_return_val_if_fail(LRS_IS_ENGINE(self), FALSE);
	g_return_val_if_fail(constraint != NULL, FALSE);
	klass = LRS_ENGINE_GET_CLASS(self);
	return klass->applies_constraint != NULL && klass->applies_constraint(self, constraint);
}

/**
 * lrs_engine_search_local:
 * @self: a local #LrsEngine (see lrs_engine_is_local())
 * @query: the query
 * @error: return location for a #GError
 *
 * Returns: (transfer container) (element-type LrsResult) (nullable): the
 *   results, each tagged with the engine id, or %NULL with @error set
 */
GPtrArray *
lrs_engine_search_local(
	LrsEngine  *self,
	LrsQuery   *query,
	GError    **error
){
	LrsEngineClass *klass;
	GPtrArray *results;
	guint i;

	g_return_val_if_fail(LRS_IS_ENGINE(self), NULL);
	g_return_val_if_fail(query != NULL, NULL);

	klass = LRS_ENGINE_GET_CLASS(self);
	if (klass->search_local == NULL) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_MODULE,
		            "engine '%s' is not a local engine", lrs_engine_get_id(self));
		return NULL;
	}
	results = klass->search_local(self, query, error);
	for (i = 0; results != NULL && i < results->len; i++) {
		LrsResult *r = g_ptr_array_index(results, i);

		lrs_result_add_engine(r, lrs_engine_get_id(self));
		if (r->position == 0)
			r->position = i + 1;
		r->category = query->category;
	}
	return results;
}

/**
 * lrs_engine_classify:
 * @self: a #LrsEngine
 * @http_status: the response status
 * @body: (nullable): the response body
 * @n_results: results parsed from @body
 *
 * Returns: the outcome
 */
LrsEngineState
lrs_engine_classify(
	LrsEngine  *self,
	guint       http_status,
	GBytes     *body,
	guint       n_results
){
	g_return_val_if_fail(LRS_IS_ENGINE(self), LRS_ENGINE_STATE_FETCH_ERROR);
	return LRS_ENGINE_GET_CLASS(self)->classify(self, http_status, body, n_results);
}

/* Reads a scalar member as text, rejecting non-scalars. */
static gboolean
scalar_member(
	YamlMapping   *config,
	const gchar   *name,
	const gchar  **out,
	GError       **error
){
	YamlNode *node = yaml_mapping_get_member(config, name);

	*out = NULL;
	if (node == NULL || yaml_node_get_node_type(node) == YAML_NODE_NULL)
		return TRUE;
	if (yaml_node_get_node_type(node) != YAML_NODE_SCALAR) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "engines.%s must be a scalar", name);
		return FALSE;
	}
	*out = yaml_node_get_scalar(node);
	return TRUE;
}

/**
 * lrs_engine_configure: (skip)
 * @self: a #LrsEngine
 * @config: (nullable): the engines.<id> mapping
 * @error: return location for a #GError
 *
 * Applies the common keys (enabled, weight, timeout_ms), then the
 * subclass's own. Values are validated; on error nothing is guaranteed to
 * have been applied, and the caller should treat the engine as broken.
 *
 * Returns: %TRUE on success
 */
gboolean
lrs_engine_configure(
	LrsEngine    *self,
	YamlMapping  *config,
	GError      **error
){
	LrsEnginePrivate *priv;
	const gchar *text;
	gchar *end;
	gdouble weight;
	guint64 timeout;

	g_return_val_if_fail(LRS_IS_ENGINE(self), FALSE);
	if (config == NULL)
		return TRUE;
	priv = lrs_engine_get_instance_private(self);

	if (!scalar_member(config, "enabled", &text, error))
		return FALSE;
	if (text != NULL) {
		if (g_ascii_strcasecmp(text, "true") == 0 || g_ascii_strcasecmp(text, "yes") == 0)
			lrs_engine_set_enabled(self, TRUE);
		else if (g_ascii_strcasecmp(text, "false") == 0 || g_ascii_strcasecmp(text, "no") == 0)
			lrs_engine_set_enabled(self, FALSE);
		else {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "engines.%s.enabled must be true or false", priv->id);
			return FALSE;
		}
	}

	if (!scalar_member(config, "weight", &text, error))
		return FALSE;
	if (text != NULL) {
		weight = g_ascii_strtod(text, &end);
		if (end == text || *end != '\0' || weight < 0.0 || weight > 100.0) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "engines.%s.weight must be a number between 0 and 100", priv->id);
			return FALSE;
		}
		priv->weight = weight;
	}

	if (!scalar_member(config, "timeout_ms", &text, error))
		return FALSE;
	if (text != NULL) {
		if (!g_ascii_string_to_unsigned(text, 10, 100, 120000, &timeout, NULL)) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "engines.%s.timeout_ms must be between 100 and 120000", priv->id);
			return FALSE;
		}
		priv->timeout_ms = (guint)timeout;
	}

	return LRS_ENGINE_GET_CLASS(self)->configure(self, config, error);
}

/**
 * lrs_category_mask_from_node: (skip)
 * @node: a scalar category name or a list of them
 * @error: return location for a #GError
 *
 * Returns: the bitmask, 0 on error
 */
guint
lrs_category_mask_from_node(
	YamlNode  *node,
	GError   **error
){
	LrsCategory category;
	guint mask;
	guint i;

	if (node == NULL)
		return 0;
	if (yaml_node_get_node_type(node) == YAML_NODE_SCALAR) {
		if (!lrs_category_from_string(yaml_node_get_scalar(node), &category)) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "unknown category '%s'",
			            yaml_node_get_scalar(node));
			return 0;
		}
		return 1u << category;
	}
	if (yaml_node_get_node_type(node) != YAML_NODE_SEQUENCE) {
		g_set_error_literal(error, LRS_ERROR, LRS_ERROR_CONFIG,
		                    "categories must be a name or a list of names");
		return 0;
	}
	mask = 0;
	for (i = 0; i < yaml_sequence_get_length(yaml_node_get_sequence(node)); i++) {
		YamlNode *item = yaml_sequence_get_element(yaml_node_get_sequence(node), i);
		guint one = lrs_category_mask_from_node(item, error);

		if (one == 0)
			return 0;
		mask |= one;
	}
	if (mask == 0)
		g_set_error_literal(error, LRS_ERROR, LRS_ERROR_CONFIG, "categories is empty");
	return mask;
}
