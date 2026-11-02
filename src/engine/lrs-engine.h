/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-engine.h - the search engine contract */

#ifndef LRS_ENGINE_H
#define LRS_ENGINE_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include <libsoup/soup.h>
#include <yaml-glib.h>
#include "lrs-types.h"
#include "model/lrs-model.h"

G_BEGIN_DECLS

#define LRS_TYPE_ENGINE (lrs_engine_get_type())
G_DECLARE_DERIVABLE_TYPE(LrsEngine, lrs_engine, LRS, ENGINE, GObject)

/**
 * LrsEngineClass:
 * @parent_class: the parent class
 * @build_message: builds the HTTP request for a query; required
 * @parse: parses a response body into results; required
 * @classify: decides the outcome from the HTTP status, the body and the
 *   number of parsed results; the default treats 403/429/503 as blocked,
 *   other non-2xx as fetch errors and zero results as empty
 * @configure: applies engine-specific configuration (engines.<id>); the
 *   default handles nothing beyond the common keys
 * @search_local: answers a query without HTTP, for an engine over local
 *   data (the index module's personal index). When set, the search
 *   service calls it instead of @build_message and @parse; it must be
 *   quick, as it runs on the search's main context. Returns the results
 *   (empty for none) or %NULL with an error
 * @applies_constraint: whether the engine applies a constraint itself (an
 *   engine's own "site:" operator). Results are still checked on their
 *   own fields; the engine only vouches for what a result cannot decide
 *   (a word missing from a snippet, a missing date). The default is
 *   %FALSE
 *
 * Virtual methods of #LrsEngine. Engines are stateless with respect to
 * individual searches: every per-search value travels in the arguments,
 * so one instance serves concurrent searches.
 */
struct _LrsEngineClass
{
	GObjectClass parent_class;

	SoupMessage *    (*build_message) (LrsEngine     *self,
	                                   LrsQuery      *query,
	                                   GError       **error);
	GPtrArray *      (*parse)         (LrsEngine     *self,
	                                   LrsQuery      *query,
	                                   const gchar   *base_uri,
	                                   GBytes        *body,
	                                   GError       **error);
	LrsEngineState   (*classify)      (LrsEngine     *self,
	                                   guint          http_status,
	                                   GBytes        *body,
	                                   guint          n_results);
	gboolean         (*configure)     (LrsEngine     *self,
	                                   YamlMapping   *config,
	                                   GError       **error);
	GPtrArray *      (*search_local)  (LrsEngine     *self,
	                                   LrsQuery      *query,
	                                   GError       **error);
	gboolean         (*applies_constraint) (LrsEngine            *self,
	                                        const LrsConstraint  *constraint);

	/*< private >*/
	gpointer padding[6];
};

const gchar *
lrs_engine_get_id(
	LrsEngine  *self
);

const gchar *
lrs_engine_get_name(
	LrsEngine  *self
);

const gchar *
lrs_engine_get_description(
	LrsEngine  *self
);

const gchar *
lrs_engine_get_homepage(
	LrsEngine  *self
);

guint
lrs_engine_get_categories(
	LrsEngine  *self
);

gboolean
lrs_engine_supports_category(
	LrsEngine    *self,
	LrsCategory   category
);

gdouble
lrs_engine_get_weight(
	LrsEngine  *self
);

guint
lrs_engine_get_timeout_ms(
	LrsEngine  *self
);

gboolean
lrs_engine_get_enabled(
	LrsEngine  *self
);

void
lrs_engine_set_enabled(
	LrsEngine  *self,
	gboolean    enabled
);

const gchar *
lrs_engine_get_disabled_reason(
	LrsEngine  *self
);

void
lrs_engine_set_disabled_reason(
	LrsEngine    *self,
	const gchar  *reason
);

gboolean
lrs_engine_get_paging(
	LrsEngine  *self
);

const gchar *
lrs_engine_get_source(
	LrsEngine  *self
);

void
lrs_engine_set_source(
	LrsEngine    *self,
	const gchar  *source
);

gboolean
lrs_engine_get_confidential(
	LrsEngine  *self
);

void
lrs_engine_set_confidential(
	LrsEngine  *self,
	gboolean    confidential
);

const gchar *
lrs_engine_get_family(
	LrsEngine  *self
);

void
lrs_engine_set_family(
	LrsEngine    *self,
	const gchar  *family
);

SoupMessage *
lrs_engine_build_message(
	LrsEngine  *self,
	LrsQuery   *query,
	GError    **error
);

GPtrArray *
lrs_engine_parse(
	LrsEngine    *self,
	LrsQuery     *query,
	const gchar  *base_uri,
	GBytes       *body,
	GError      **error
);

gboolean
lrs_engine_applies_constraint(
	LrsEngine            *self,
	const LrsConstraint  *constraint
);

gboolean
lrs_engine_is_local(
	LrsEngine  *self
);

GPtrArray *
lrs_engine_search_local(
	LrsEngine  *self,
	LrsQuery   *query,
	GError    **error
);

LrsEngineState
lrs_engine_classify(
	LrsEngine  *self,
	guint       http_status,
	GBytes     *body,
	guint       n_results
);

gboolean
lrs_engine_configure(
	LrsEngine    *self,
	YamlMapping  *config,
	GError      **error
);

guint
lrs_category_mask_from_node(
	YamlNode  *node,
	GError   **error
);

G_END_DECLS

#endif /* LRS_ENGINE_H */
