/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* ai-render.h - safe HTML from model output, and the grounding prompt */

#ifndef LRS_AI_RENDER_H
#define LRS_AI_RENDER_H

#include <libresearch.h>

G_BEGIN_DECLS

gchar *
lrs_ai_markdown_to_html(
	const gchar  *markdown,
	GPtrArray    *sources
);

gchar *
lrs_ai_build_prompt(
	const gchar  *query,
	GPtrArray    *sources,
	GPtrArray    *excerpts
);

const gchar *
lrs_ai_default_system_prompt(void);

const gchar *
lrs_ai_research_system_prompt(void);

GPtrArray *
lrs_ai_research_select(
	GPtrArray  *pool,
	guint       max,
	gdouble     min_relevance,
	gboolean   *judged
);

gchar *
lrs_ai_build_research_prompt(
	const gchar  *query,
	GPtrArray    *sources,
	GPtrArray    *excerpts
);

G_END_DECLS

#endif /* LRS_AI_RENDER_H */
