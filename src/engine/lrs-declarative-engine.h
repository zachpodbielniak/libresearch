/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-declarative-engine.h - engines defined entirely in YAML */

#ifndef LRS_DECLARATIVE_ENGINE_H
#define LRS_DECLARATIVE_ENGINE_H

#if !defined(LRS_INSIDE) && !defined(LRS_COMPILATION)
#error "Only <libresearch.h> can be included directly."
#endif

#include "engine/lrs-engine.h"

G_BEGIN_DECLS

#define LRS_TYPE_DECLARATIVE_ENGINE (lrs_declarative_engine_get_type())
G_DECLARE_FINAL_TYPE(LrsDeclarativeEngine, lrs_declarative_engine, LRS,
                     DECLARATIVE_ENGINE, LrsEngine)

LrsEngine *
lrs_declarative_engine_new(
	YamlMapping  *definition,
	const gchar  *source,
	GError      **error
);

LrsEngine *
lrs_declarative_engine_new_from_data(
	const gchar  *yaml,
	gssize        length,
	const gchar  *source,
	GError      **error
);

LrsEngine *
lrs_declarative_engine_new_derived(
	LrsDeclarativeEngine  *base,
	const gchar           *id,
	YamlMapping           *config,
	GError               **error
);

gboolean
lrs_declarative_engine_has_token(
	LrsDeclarativeEngine  *self
);

const gchar *
lrs_declarative_engine_get_token_error(
	LrsDeclarativeEngine  *self
);

gboolean
lrs_declarative_engine_get_allow_public(
	LrsDeclarativeEngine  *self
);

const gchar *
lrs_declarative_engine_get_format(
	LrsDeclarativeEngine  *self
);

const gchar *
lrs_declarative_engine_get_var(
	LrsDeclarativeEngine  *self,
	const gchar           *name
);

gchar *
lrs_declarative_engine_render_query(
	LrsDeclarativeEngine  *self,
	LrsQuery              *query
);

gboolean
lrs_declarative_engine_approximates_time(
	LrsDeclarativeEngine  *self,
	LrsQuery              *query
);

gboolean
lrs_declarative_engine_supports_time_range(
	LrsDeclarativeEngine  *self,
	LrsTimeRange           time_range
);

gboolean
lrs_declarative_engine_has_operators(
	LrsDeclarativeEngine  *self
);

gboolean
lrs_engine_definition_is_complete(
	YamlMapping  *mapping
);

G_END_DECLS

#endif /* LRS_DECLARATIVE_ENGINE_H */
